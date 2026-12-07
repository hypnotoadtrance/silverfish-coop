"""Supervise an isolated staged Host or Join handoff from the stock title."""

import asyncio
from collections.abc import Awaitable, Callable, Mapping
from dataclasses import dataclass, replace
from functools import partial
import math
import os
from pathlib import Path
import re
import time
import uuid

from . import native_session_exit, native_title_entry, runtime
from .campaign import CampaignReadBusyError
from .control import Control
from .embedded_engine import _CREATOR_MAP, unowned_resident_title
from .join_admission import HOST_MAP_REFUSALS, JoinRefused
from .steam_transport import SteamLobbyChanged
from .title_handoff import ACTIONS, TOKEN, Claim, HostDefaults, TitleHandoff, _isolated_stock_title, _stock_title
from .title_host_campaigns import CampaignEntry, TitleHostCampaigns


STATUS_FILE = "title-session-status.json"
_ROLE = {"host": "host", "join": "client"}
_GAME_PHASE = {"host": "hosting", "join": "connected"}
_PROGRESS = {"starting", "character_creation", "waiting_for_host", "hosting", "connected", "reconnecting"}
_TITLE_ACTIVE = {"waiting_title", "offered", "starting", "ready", "failed"}
_TITLE_EVENTS = {"ready", "stopped", "failed", "cleanup_unverified"}
_TITLE_RETURN_WAIT = 2.0


@dataclass(frozen=True)
class SessionPlan:
    """Trusted starter and its private status reader and extra readiness checks.

    The starter owns the child resources until it exits, including on cancellation.
    Its progress uses the existing Control status envelope. A resident starter
    can also expose the current game frame from its own bridge.
    """

    start: Callable[..., Awaitable[str | None]]
    read_status: Callable[[], dict | None]
    ready: Callable[[dict], bool]
    producer_pid: Callable[[Claim], int | None] | None = None
    resolve_claim: Callable[[Claim], "SessionPlan"] | None = None
    read_game: Callable[[], dict | None] | None = None
    recover_host: Callable[[tuple[str, int]], "SessionPlan"] | None = None


def _read_plan_status(plan: SessionPlan) -> dict:
    try:
        status = plan.read_status()
    except (OSError, ValueError):
        return {}
    return status if isinstance(status, dict) else {}


def _is_attempt(status: dict, baseline: str | None, started: float, action: str, producer_pid: int | None) -> bool:
    generation = status.get("generation")
    child_started, updated = status.get("started_unix"), status.get("updated_unix")
    return (
        type(producer_pid) is int and producer_pid > 0 and status.get("schema") == 1
        and type(status.get("pid")) is int and status["pid"] == producer_pid
        and status.get("role") == _ROLE[action]
        and isinstance(generation, str) and generation != baseline and re.fullmatch(r"[a-f0-9]{32}", generation)
        and type(child_started) in (int, float) and type(updated) in (int, float)
        and math.isfinite(child_started) and math.isfinite(updated)
        and started <= child_started <= updated <= time.time()
    )


def _ready(status: dict, action: str) -> bool:
    game = status.get("game")
    if not isinstance(game, dict) or status.get("active") is not True:
        return False
    phase = _GAME_PHASE[action]
    area = game.get("map")
    return (
        (status.get("state"), game.get("state"), game.get("mode")) == (phase, phase, _ROLE[action])
        and isinstance(area, str) and area.startswith("/Game/") and area != native_title_entry.MAP
        and game.get("server_connection") is (action == "join")
        and (action == "host" or status.get("link_connected") is True)
    )


def _host_creator_progress(frame):
    if not isinstance(frame, dict):
        return None
    creator = frame.get("native_stock_creator")
    scope, sequence = frame.get("save_scope"), frame.get("sequence")
    if (frame.get(runtime.NATIVE_RESIDENT_HOST_STATUS) is not True
            or (frame.get("mode"), frame.get("state"), frame.get("map")) != ("host", "opening", _CREATOR_MAP)
            or frame.get("server_connection") is not False
            or not isinstance(creator, dict) or creator.get("state") != "creating"
            or not isinstance(scope, str) or not TOKEN.fullmatch(scope)
            or type(sequence) is not int or sequence <= 0):
        return None
    slot = creator.get("working_slot")
    if not isinstance(slot, str) or not re.fullmatch(r"SFCoopLive_[a-f0-9]{32}", slot):
        return None
    return scope, slot, sequence


def host_plan(work: Path, campaign: Path, bind: str, port: int, *, headless: bool = False,
              expected_map: str | None = None, **options) -> SessionPlan:
    """Bind a known campaign and a concrete public port to the offered Host action."""
    from .service import host_game

    if type(port) is not int or not 1 <= port <= 65535:
        raise ValueError("The title Host action requires a concrete UDP port")
    area = expected_map or options.get("start_zone")
    return SessionPlan(
        partial(host_game, work, campaign, bind, port, headless, **options),
        partial(runtime.read_json, campaign / "run" / "status.json"),
        lambda status: status.get("endpoint") == {"address": bind, "port": port}
        and (area is None or status["game"]["map"] == area),
    )


def join_plan(work: Path, profile: Path, invitation: Path, *, headless: bool = False,
              character_id: str | None = None, **options) -> SessionPlan:
    """Bind a validated invitation and exact selected character to the Join action."""
    from .service import join_game, load_invite

    build = runtime.staged_build(work)
    invite = load_invite(invitation, build)
    selected = invite["character_id"] if character_id is None else character_id
    if not isinstance(selected, str) or str(uuid.UUID(selected)) != selected:
        raise ValueError("The title Join action requires an exact character ID")

    async def start():
        if load_invite(invitation, runtime.staged_build(work)) != invite:
            raise ValueError("The selected invitation changed")
        await join_game(work, profile, invitation, headless, selected, **options)

    return SessionPlan(start, partial(runtime.read_json, profile / "run" / "status.json"),
                       lambda status: status.get("character_id") == selected
                       and status.get("gameplay_fresh") is True)


class TitleSession:
    """Own a staged title offer, then the verified child session for its lifetime."""

    def __init__(self, bridge: runtime.Bridge, plans: Mapping[str, SessionPlan], *,
                 retire_title=None, on_title_ready: Callable[[], None] | None = None,
                 title_saved_directory: Path | None = None, poll_interval: float = .1,
                 startup_timeout: float = 120, stall_timeout: float = 60, control: Control | None = None,
                 join_settings=None, resident: bool = False,
                 host_campaign_scan: Callable[[], tuple[CampaignEntry, ...]] | None = None,
                 host_defaults: HostDefaults | None = None, host_campaign_manage=None, profile_avatars=None,
                 native_forms=None, selectable_roles: bool = False):
        self._plans = dict(plans)
        if any(action not in ACTIONS or not isinstance(plan, SessionPlan) for action, plan in self._plans.items()):
            raise ValueError("Expected supervisor plans for the Host and Join actions")
        if not (math.isfinite(poll_interval) and math.isfinite(startup_timeout) and math.isfinite(stall_timeout)
                and 0 < poll_interval < min(startup_timeout, stall_timeout)):
            raise ValueError("Expected bounded title supervision intervals")
        if (on_title_ready is None) != (title_saved_directory is None):
            raise ValueError("The title handoff requires an isolated save directory and readiness callback")
        if resident and (title_saved_directory is None or retire_title is not None):
            raise ValueError("The resident supervisor requires its current title profile")
        if selectable_roles and (not resident or native_forms is None):
            raise ValueError("Selectable native roles require the resident title forms")
        if (host_campaign_scan is not None or host_defaults is not None) and (not resident or "host" not in self._plans):
            raise ValueError("Saved campaigns and Host defaults require a resident Host offer")
        self._bridge = bridge
        self._host_defaults = host_defaults
        if host_campaign_manage is not None and host_campaign_scan is None:
            raise ValueError("Campaign management requires the resident campaign list")
        self._host_campaigns = (TitleHostCampaigns(bridge.directory, host_campaign_scan, host_campaign_manage, profile_avatars)
                                if host_campaign_scan and native_forms is None else None)
        self._native_forms = native_forms
        self._status_path = bridge.directory / STATUS_FILE
        self._retire_title = retire_title or partial(runtime.stop_game, bridge.process)
        self._on_title_ready = on_title_ready
        self._title_saved_directory = title_saved_directory
        self._resident = resident
        self._selectable_roles = selectable_roles
        self._poll_interval = poll_interval
        self._startup_timeout = startup_timeout
        self._stall_timeout = stall_timeout
        self._handoff = None
        self._published = None
        self._last_failure = None
        self._notice = None
        self._recover_host = None
        self._starting = False
        self._cancel_requested = False
        self._control = control
        self._join_settings = join_settings
        self._control_published_at = None
        self._control_generation = None
        self._local_request = None
        self.return_to_title = False

    def cancel_start(self) -> bool:
        """Cancel only the pending start, allowing a new offer after child cleanup."""
        if not self._starting:
            return False
        self._cancel_requested = True
        return True

    def _publish(self, state: str, **fields) -> None:
        status = dict(schema=1, state=state, last_failure=self._last_failure, **fields)
        changed = status != self._published
        if changed:
            runtime.write_json(self._status_path, dict(status, updated_unix=time.time()))
            self._published = status
        self._publish_control(force=changed)
        if self._control is not None and changed and state in _TITLE_EVENTS:
            self._control.event("title_" + state, **fields, last_failure=self._last_failure)

    def _publish_control(self, *, force=False) -> None:
        if self._control is None or self._published is None:
            return
        now = time.monotonic()
        state = self._published["state"]
        generation = self._handoff.generation if state == "offered" else None
        if (force or generation != self._control_generation or self._control_published_at is None
                or now - self._control_published_at >= 2):
            self._control.status(role="title", active=state in _TITLE_ACTIVE, state=state, handoff_generation=generation,
                                 actions=self._published.get("actions", []), attempt=self._published.get("attempt"),
                                 progress=self._published.get("progress"), last_failure=self._last_failure)
            self._control_published_at, self._control_generation = now, generation

    def _poll_control(self, snapshot=None, *, attempt=None) -> None:
        if self._control is None:
            return
        self._publish_control()
        for path, request in self._control.requests():
            if self._local_request is not None and path == self._local_request[0]:
                continue
            command, generation = request.get("action"), request.get("handoff_generation")
            keys = {"generation", "action", "handoff_generation"}
            if command == "title-select":
                keys.add("role")
            if (command not in ("title-select", "title-cancel") or request.keys() != keys
                    or not isinstance(generation, str) or not TOKEN.fullmatch(generation) or generation == "0" * 32):
                self._control.respond(path, False, error="title_invalid_request")
            elif command == "title-select":
                role = request["role"]
                if role not in ACTIONS:
                    self._control.respond(path, False, error="title_invalid_request")
                    continue
                try:
                    error = self._handoff.queue_local(snapshot, generation, path.stem, role)
                except OSError:
                    error = "mailbox_unavailable"
                if error:
                    self._control.respond(path, False, error="title_" + error)
                else:
                    self._local_request = path, generation, role
            elif not self._starting or attempt is None:
                self._control.respond(path, False, error="title_launch_not_pending")
            elif generation != attempt["generation"]:
                self._control.respond(path, False, error="title_stale_generation")
            elif self._cancel_requested:
                self._control.respond(path, False, error="title_cancel_pending")
            else:
                self.cancel_start()
                self._control.respond(path, True, state="accepted", attempt=attempt)
                self._control.event("title_cancel_accepted", attempt=attempt)

    def _selected(self, claim: Claim | None) -> None:
        if self._control is None:
            return
        source = "panel"
        if self._local_request is not None:
            path, generation, role = self._local_request
            error = self._handoff.last_refusal
            if claim is not None and (claim.request_id, claim.generation, claim.action) == (path.stem, generation, role):
                source = "control"
                attempt = dict(action=claim.action, request_id=claim.request_id, generation=claim.generation)
                self._control.respond(path, True, state="accepted", attempt=attempt)
            elif claim is not None or error or self._handoff.generation != generation:
                self._control.respond(path, False, error="title_" + (error or "handoff_consumed"))
            else:
                return
            self._local_request = None
        if claim is not None:
            self._control.event("title_selection_accepted", source=source,
                                attempt=dict(action=claim.action, request_id=claim.request_id, generation=claim.generation))

    def _solo_title(self, snapshot) -> bool:
        stock = _isolated_stock_title(snapshot, self._title_saved_directory)
        if not stock or snapshot.get("save_scope", False) is not None:
            return False
        if not self._selectable_roles:
            return True
        frame = self._bridge.snapshot()
        neutral = (unowned_resident_title(frame, self._title_saved_directory)
                   if self._bridge.status_source == "memory" else None)
        return bool(neutral and neutral[1] == stock[1])

    async def _wait_for_solo_return(self, previous_sequence: int, *, wait_until_exit: bool = False) -> None:
        if self._native_forms is None:
            await self._bridge.wait_for(
                lambda snapshot: self._solo_title(snapshot) and snapshot["sequence"] > previous_sequence,
                timeout=_TITLE_RETURN_WAIT,
            )
            return

        first = None
        async with asyncio.timeout(None if wait_until_exit else _TITLE_RETURN_WAIT):
            while self._bridge.process.poll() is None:
                snapshot = self._native_forms.snapshot()
                current = _stock_title(snapshot) if self._solo_title(snapshot) else None
                if current is None or current[0] <= previous_sequence:
                    first = None
                elif first is None or first[1] != current[1]:
                    first = current
                elif current[0] > first[0]:
                    return
                await asyncio.sleep(self._poll_interval)
        raise RuntimeError("The game exited before the native stock title returned")

    async def run(self) -> None:
        if self._handoff is not None:
            raise RuntimeError("This title supervisor is already running")
        self._handoff = TitleHandoff(self._bridge.directory, in_memory=self._native_forms is not None)
        initial_frame = None
        title_deadline = time.monotonic() + min(self._startup_timeout, 45)
        actions = [action for action in ACTIONS if action in self._plans]
        creator_trip = False
        try:
            while self._bridge.process.poll() is None:
                snapshot = self._native_forms.snapshot() if self._native_forms is not None else self._bridge.snapshot()
                plans = {} if self._resident and snapshot is not None and not self._solo_title(snapshot) else self._plans
                stock_notice = self._notice if self._native_forms is None else None
                offered = self._handoff.refresh(snapshot, plans, host_defaults=self._host_defaults, notice=stock_notice)
                if self._native_forms is not None:
                    offered = await self._native_forms.offer(self._handoff.generation if offered else None,
                                                             actions, snapshot, notice=self._notice,
                                                             can_resume_host=self._recover_host is not None)
                if self._host_campaigns is not None:
                    generation = self._handoff.generation if offered else None
                    self._host_campaigns.poll(generation)
                    await self._host_campaigns.service(generation)
                if self._on_title_ready is not None:
                    panel = snapshot.get(native_title_entry.PANEL_KEY, {}) if snapshot else {}
                    frame = _isolated_stock_title(snapshot, self._title_saved_directory) if offered else None
                    panel_states = ("ready", "pending") if self._resident else ("ready",)
                    if self._native_forms is None and (
                            not isinstance(panel, dict) or panel.get("state") not in panel_states
                            or (panel.get("mounted"), panel.get("actions")) != (True, actions)):
                        frame = None
                    if frame and initial_frame and frame[1] == initial_frame[1] and frame[0] > initial_frame[0]:
                        self._publish("offered", actions=actions)
                        self._on_title_ready()
                        self._on_title_ready = None
                    else:
                        initial_frame = frame
                        if time.monotonic() >= title_deadline:
                            raise TimeoutError("The isolated co-op title did not become ready")
                        if self._control is not None:
                            self._publish("waiting_title", actions=[])
                            self._poll_control()
                        await asyncio.sleep(self._poll_interval)
                        continue
                if self._native_forms is not None and offered and snapshot:
                    await self._native_forms.service(self._handoff)
                elif self._native_forms is None and self._join_settings is not None:
                    creator_trip = creator_trip or bool(snapshot and snapshot.get("native_guest_stock_creator"))
                    if offered and creator_trip:
                        self._join_settings.resume_creator(self._handoff.generation)
                        creator_trip = False
                    if offered or not creator_trip:
                        self._join_settings.poll(self._handoff.generation if offered else None)
                self._poll_control(snapshot)
                claim = self._handoff.poll(snapshot)
                self._selected(claim)
                if claim is None:
                    self._publish("offered" if offered else "waiting_title", actions=actions if offered else [])
                    await asyncio.sleep(self._poll_interval)
                    continue
                if await self._launch(claim, _stock_title(snapshot)):
                    return
                if self._native_forms is not None:
                    await self._native_forms.close()
                self._handoff = TitleHandoff(self._bridge.directory, in_memory=self._native_forms is not None)
            self._publish("title_exited")
            if self._on_title_ready is not None:
                raise RuntimeError("The game exited before the isolated co-op title was ready")
        except asyncio.CancelledError:
            self._publish("cancelled")
            raise
        finally:
            if self._local_request is not None:
                self._control.respond(self._local_request[0], False, error="title_stock_title_unready")
                self._local_request = None
            self._handoff.close()
            if self._host_campaigns is not None:
                await self._host_campaigns.close()
            if self._native_forms is not None:
                await self._native_forms.close()
            elif self._join_settings is not None:
                self._join_settings.poll(None)

    async def _launch(self, claim: Claim, original_title: tuple) -> bool:
        from .service import NATIVE_RUNTIME_RETIREMENT_WAIT, NATIVE_RUNTIME_RETIRING

        recover_host, self._recover_host = self._recover_host, None
        self._notice = None
        plan = claim.binding
        attempt = {key: getattr(claim, key) for key in ("action", "request_id", "generation")}
        try:
            if claim.recover_host:
                if self._native_forms is None or claim.action != "host" or recover_host is None:
                    raise ValueError("The previous host campaign is not available for recovery")
                plan = await asyncio.to_thread(recover_host)
            elif claim.stock_resume:
                if claim.host_settings is None or plan.resolve_claim is None:
                    raise ValueError("The campaign was not offered for resume")
                name = claim.host_settings[0]
                entry = None
                if self._native_forms is not None:
                    entry = self._native_forms.selected_campaign(name)
                elif self._host_campaigns is not None:
                    entry = self._host_campaigns.offered_campaign(claim.generation, name)
                if entry is None:
                    raise ValueError("The campaign was not offered for resume")
                checkpoint = str(uuid.UUID(entry.campaign_id)), entry.revision
                plan = await asyncio.to_thread(plan.resolve_claim, replace(claim, expected_checkpoint=checkpoint))
            elif plan.resolve_claim is not None:
                plan = plan.resolve_claim(claim)
            if not isinstance(plan, SessionPlan):
                raise ValueError("Expected a resolved title session plan")
        except (OSError, TypeError, ValueError, RuntimeError) as error:
            code = "title_settings_invalid"
            if self._resident:
                if claim.recover_host and isinstance(error, CampaignReadBusyError):
                    # The resolver only reads the checkpoint and has not started a host.
                    self._recover_host = recover_host
                    self._notice = "retry-recover-host"
                    code = "checkpoint_read_busy"
                else:
                    self._notice = f"start-{claim.action}"
            self._last_failure = dict(attempt, code=code)
            self._publish("failed", attempt=attempt)
            return False
        finally:
            if self._host_campaigns is not None:
                self._host_campaigns.poll(None)
            if self._join_settings is not None and self._native_forms is None:
                self._join_settings.poll(None)
        baseline = _read_plan_status(plan).get("generation")
        started_wall, started = time.time(), time.monotonic()
        last_progress, deadline = started, started + self._startup_timeout
        progress, ready_at, child_generation = None, None, None
        creator_sequence = 0
        runtime_wait_started = False
        admission_reason = None
        error = "child_exited_before_ready"
        self._starting = True
        self._cancel_requested = False
        self._publish("starting", attempt=attempt, progress="launching")

        def producer_pid():
            return os.getpid() if plan.producer_pid is None else plan.producer_pid(claim)

        async def start():
            if plan.producer_pid is None:
                return await plan.start()
            return await plan.start(claim)

        task = asyncio.create_task(start())
        read_game = plan.read_game if self._resident else None
        retired = False
        try:
            while not task.done():
                self._poll_control(attempt=attempt)
                if self._cancel_requested:
                    error = "start_cancelled"
                    break
                if self._bridge.process.poll() is not None:
                    error = "title_exited"
                    break
                snapshot = self._bridge.snapshot() if read_game is None else None
                title = _stock_title(snapshot)
                if not self._resident and snapshot is not None and (title is None or title[1] != original_title[1]):
                    error = "stock_title_changed"
                    break
                now = time.monotonic()
                status = _read_plan_status(plan)
                verified = _is_attempt(status, baseline, started_wall, claim.action, producer_pid())
                if verified:
                    if child_generation is not None and status["generation"] != child_generation:
                        error = "child_generation_changed"
                        break
                    child_generation = status["generation"]
                if verified and status.get("active") is True and status.get("state") in _PROGRESS:
                    game = status.get("game")
                    if self._resident and claim.action == "host" and status["state"] == "character_creation":
                        expected = _host_creator_progress(game)
                        if expected is not None and read_game is not None:
                            try:
                                current = _host_creator_progress(read_game())
                            except (OSError, RuntimeError, ValueError):
                                current = None
                            if (current is not None and current[:2] == expected[:2]
                                    and current[2] >= expected[2] and current[2] > creator_sequence):
                                # The child writes phase changes once. An advancing editor frame is live progress.
                                creator_sequence = current[2]
                                last_progress = now
                                deadline = max(deadline, now + self._stall_timeout)
                    if (claim.action == "join" and status["state"] == "waiting_for_host"
                            and status.get("wait_reason") == NATIVE_RUNTIME_RETIRING
                            and 0 <= time.time() - status["updated_unix"] <= 5):
                        if not runtime_wait_started:
                            deadline = max(deadline, now + NATIVE_RUNTIME_RETIREMENT_WAIT + 20)
                            runtime_wait_started = True
                        last_progress = now
                    sequence = game.get("sequence") if isinstance(game, dict) else None
                    observed = status["generation"], status["state"], sequence, status.get("wait_reason")
                    if progress != observed:
                        progress, last_progress = observed, now
                        self._publish("starting", attempt=attempt, progress=status["state"])
                if now >= deadline or now - last_progress >= self._stall_timeout:
                    error = "startup_timeout" if now >= deadline else "startup_stalled"
                    break
                if (verified and time.time() - status["updated_unix"] <= 12
                        and _ready(status, claim.action) and plan.ready(status)):
                    if ready_at is None:
                        ready_at = title[0] if title else original_title[0]
                    if self._resident:
                        game = status["game"]
                        if read_game is not None:
                            snapshot = read_game()
                        ready_here = (snapshot is not None and snapshot.get("mode") == game["mode"]
                                      and snapshot.get("state") == game["state"] and snapshot.get("map") == game["map"]
                                      and (read_game is None or snapshot.get("save_scope") == game.get("save_scope"))
                                      and snapshot.get("sequence", 0) >= game.get("sequence", 0))
                    else:
                        ready_here = title and title[0] > max(ready_at, original_title[0])
                    if ready_here:
                        self._starting = False
                        if not self._resident:
                            await self._retire_title()
                        retired = True
                        self._last_failure = None
                        self._publish("ready", attempt=attempt, progress=_GAME_PHASE[claim.action])
                        while self._control is not None and not task.done():
                            self._poll_control()
                            await asyncio.wait((task,), timeout=self._poll_interval)
                        try:
                            reason = await task
                        except Exception as failure:
                            if not self._resident:
                                raise
                            if claim.action == "join" and isinstance(failure, JoinRefused) and failure.reason is not None:
                                error, admission_reason = "join_refused", failure.reason
                            else:
                                error = "session_failed"
                            break
                        if self._resident:
                            error = None
                            break
                        if reason in native_session_exit.ORDERLY_REASONS:
                            final = _read_plan_status(plan)
                            self.return_to_title = (
                                _is_attempt(final, baseline, started_wall, claim.action, producer_pid())
                                and final["generation"] == child_generation and final.get("active") is False
                                and final.get("state") == "stopped" and final.get("stop_reason") == reason
                            )
                        self._publish("stopped", attempt=attempt)
                        return True
                else:
                    ready_at = None
                await asyncio.sleep(self._poll_interval)
            if not retired:
                if task.cancelled():
                    error = "start_cancelled"
                elif task.done() and (failure := task.exception()) is not None:
                    error = "launch_failed"
                    if claim.action == "join":
                        if isinstance(failure, SteamLobbyChanged):
                            error = "steam_lobby_closed"
                        elif isinstance(failure, JoinRefused) and failure.reason is not None:
                            error, admission_reason = "join_refused", failure.reason
        except (OSError, RuntimeError, ValueError):
            if retired:
                error = "session_failed"
                if not self._resident:
                    self._last_failure = dict(attempt, code=error)
                    self._publish("stopped", attempt=attempt)
                    return True
            else:
                error = "title_retire_failed" if not self._starting else "readiness_failed"
        finally:
            self._starting = False
            if not task.done():
                task.cancel()
            cleanup = asyncio.gather(task, return_exceptions=True)
            interrupted = False
            while not cleanup.done():
                try:
                    await asyncio.shield(cleanup)
                except asyncio.CancelledError:
                    interrupted = True
            if interrupted:
                raise asyncio.CancelledError
        status = _read_plan_status(plan)
        current = _is_attempt(status, baseline, started_wall, claim.action, producer_pid())
        cleanup_proven = (current and status.get("active") is False
                          and (child_generation is None or status["generation"] == child_generation)
                          and status.get("state") in {"failed", "stopped"} and status.get("cleanup_failed") is not True)
        unsafe = (current or child_generation is not None) and not cleanup_proven
        # Native startup can acquire a lease before the host worker publishes status.
        # Require fresh unowned title frames after any interrupted recovery in this window.
        recovery_before_status = (claim.recover_host and not current and child_generation is None
                                  and error in {"launch_failed", "startup_stalled", "startup_timeout", "start_cancelled"})
        if self._resident and (cleanup_proven or recovery_before_status):
            reason = status.get("stop_reason")
            try:
                try:
                    await self._wait_for_solo_return(original_title[0])
                except TimeoutError:
                    if not (cleanup_proven and self._native_forms is not None
                            and (reason in native_session_exit.RECOVERY_REASONS or admission_reason in HOST_MAP_REFUSALS)):
                        raise
                    # Cleanup has finished. Keep the offer closed while the stock title catches up.
                    self._publish("waiting_title", attempt=attempt, progress="returning")
                    await self._wait_for_solo_return(original_title[0], wait_until_exit=True)
            except (OSError, RuntimeError, ValueError):
                unsafe = True
            if not unsafe:
                if reason == "creator_cancelled" or (
                        retired and error is None and status["state"] == "stopped"
                        and reason not in native_session_exit.RECOVERY_REASONS):
                    self._last_failure = None
                    self._publish("stopped", attempt=attempt)
                    return False
                if retired:
                    if admission_reason is not None and self._native_forms is not None:
                        self._notice = f"refusal-{admission_reason}-join"
                    elif claim.action == "join" and reason in native_session_exit.GUEST_REJOIN_REASONS:
                        self._notice = {
                            native_session_exit.GUEST_TITLE_RETRY_EXHAUSTED: "retry-guest-join",
                            native_session_exit.GUEST_INITIAL_ATTACHMENT_FAILED: "retry-initial-join",
                        }.get(reason, "reconnect-join")
                    else:
                        self._notice = f"recover-{claim.action}"
                    if admission_reason is None:
                        error = "session_failed"
                    if (reason in native_session_exit.HOST_RECOVERY_REASONS and claim.action == "host"
                            and self._native_forms is not None and plan.recover_host is not None):
                        # The recovery plan revalidates the committed checkpoint after
                        # the game proves the previous host role was released.
                        campaign = status.get("campaign")
                        if isinstance(campaign, dict):
                            identity, revision = campaign.get("campaign_id"), campaign.get("revision")
                            if isinstance(identity, str) and type(revision) is int and revision > 0:
                                self._recover_host = partial(plan.recover_host, (identity, revision))
        if self._resident and not unsafe and not retired:
            if claim.recover_host and (cleanup_proven or recovery_before_status):
                self._recover_host = recover_host
                self._notice = "recover-host" if error == "start_cancelled" else "retry-recover-host"
            elif error != "start_cancelled":
                self._notice = f"start-{claim.action}"
                if self._native_forms is not None:
                    if (claim.action == "join" and cleanup_proven
                            and status.get("stop_reason") == native_session_exit.GUEST_INITIAL_ATTACHMENT_FAILED):
                        self._notice = "retry-initial-join"
                    elif error == "steam_lobby_closed":
                        self._notice = "steam-closed-join"
                    elif admission_reason is not None:
                        self._notice = f"refusal-{admission_reason}-join"
        self._last_failure = dict(attempt, code="cleanup_unverified" if unsafe else error)
        if recovery_before_status and error == "launch_failed":
            self._last_failure["error_type"] = type(task.exception()).__name__
        if not unsafe and admission_reason is not None:
            self._last_failure["reason"] = admission_reason
        self._publish("cleanup_unverified" if unsafe else "failed", attempt=attempt)
        return unsafe

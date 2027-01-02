"""Apply independent authenticated guest leases to the staged game host."""

import asyncio
import contextlib
import math
import time
from collections.abc import Iterator

from . import link, native_trade_screen, party
from .join_admission import ENROLLMENT_PENDING
from .party_members import PartyMember, PartyMemberError, PartyMembers
from .runtime import NATIVE_RESIDENT_HOST_STATUS
from .service import Host, POSITION_MAX_AGE, PROTOCOL, _pawn, guest_arrival_positions
from .travel import SLATE


NATIVE_HANDSHAKE_TIMEOUT = 35.0


class MultiHost(Host):
    def __init__(self, *args, max_guests: int, **kwargs):
        super().__init__(*args, **kwargs)
        if not self.enrollment or not self.native_profile or not self.persist_native_guest:
            raise ValueError("Multi-guest hosting requires staged exact native enrollment and detached saves")
        self.members = PartyMembers(self.store, max_guests=max_guests, enrollment=self.enrollment)
        self.returning_guests: list[str] = []
        self.native_handshake: tuple[int, float] | None = None
        self.handshake_census_floor: int | None = None
        self.return_waiting: int | None = None
        self.return_retried: set[str] = set()
        self.return_retry_request: tuple[int, int, asyncio.Future] | None = None
        self.released_trade_seats = {}

    def _return_block_reason(self) -> str | None:
        # The new listener can open before the durable wipe and host respawn are complete.
        if self.transitioning or self.returning_guests and (
            self.party["wipe"] is not None or "host" in self.party["pending_spawns"]
        ):
            return "travel_in_progress"
        if self.handshake_census_floor is not None and self.last_game.get("sequence", 0) <= self.handshake_census_floor:
            return ENROLLMENT_PENDING
        return None

    def _update_native_relay(self) -> None:
        if self.relay is None:
            return
        allowed = set(self.enrollment.assignments)
        pending = self.enrollment.pending
        if pending and not self._return_block_reason():
            allowed.add(pending.guest_id)
            if self.native_handshake is None or self.native_handshake[0] != pending.id:
                self.native_handshake = (pending.id, time.monotonic() + NATIVE_HANDSHAKE_TIMEOUT)
        else:
            self.native_handshake = None
        self.relay.restrict_game_routes(allowed)

    def admit(self, request: dict) -> dict:
        if request.get("catalog") is True:
            return super().admit(request)
        if self.stopping:
            return {"accepted": False, "reason": "host_unavailable"}
        reason = self._return_block_reason()
        if self.last_game.get("state") != "hosting" and reason != "travel_in_progress":
            return {"accepted": False, "reason": "host_unavailable"}
        if reason:
            return {"accepted": False, "reason": reason}
        if request["protocol_version"] != PROTOCOL or request["game_build"] != self.game_build:
            return {"accepted": False, "reason": "incompatible_game_or_protocol"}
        if reason := self.restart_admission_refusal(request, capacity=self.members.max_guests):
            return {"accepted": False, "reason": reason}
        if self.party["wipe"] and request["character_id"] not in self.party["wipe"]["roster"]:
            return {"accepted": False, "reason": "wipe_in_progress"}
        previous = self.members.get(request["guest_id"])
        runtime = self.runtime_admission(request, previous.character_id if previous else None,
                                         previous.runtime_id if previous else None,
                                         disconnected=previous is not None and previous.disconnected_at is not None,
                                         grace_until=previous.grace_until if previous else None)
        if runtime.get("accepted") is False:
            return runtime
        try:
            admitted = self.members.admit(request["guest_id"], request["credential"], request["character_id"], self.last_game)
        except PartyMemberError as error:
            reason = error.reason
            if reason in ("enrollment_in_progress", "known_pawn_pending", "slot_cleanup_pending"):
                reason = ENROLLMENT_PENDING
            elif reason not in ("party_full", "guest_or_character_unavailable"):
                reason = "native_roster_unavailable"
            return {"accepted": False, "reason": reason}
        self._update_native_relay()
        member = admitted.member
        member.runtime_id = request.get("runtime_id")
        if previous and runtime.get("rotate_game_route"):
            self.report_guest_runtime_retired(member.guest_id, keep_departure=True)
            member.spawn_near_host = True
        else:
            self.guest_runtime_replacements.pop(member.guest_id, None)
            self.guest_disconnect_retention_failures.pop(member.guest_id, None)
        self.control.event("guest_link_authenticated", guest_id=member.guest_id, character_id=member.character_id,
                           role=member.role, resumed=admitted.resumed)
        return {"accepted": True, "resumed": admitted.resumed, "character_id": member.character_id,
                "session_id": self.control.generation, "zone_epoch": self.zone_epoch, "zone": self.last_game["map"],
                **runtime}

    def disconnected(self, guest_id: str) -> None:
        if self.stopping:
            return
        intentional = self.consume_guest_leave(guest_id)
        member = self.members.get(guest_id)
        abandoned = member is not None and not member.entered and member.binding is None
        member = self.members.disconnect(guest_id, intentional=intentional or abandoned)
        if member is None:
            return
        self.released_trade_seats.pop(guest_id, None)
        self.interrupt_departure_reports(member.character_id)
        pending = self.enrollment.pending
        if pending and pending.guest_id == guest_id and member.binding is None:
            self.enrollment.cancel(pending.id)
            # Drain any half-open stock connection before opening the next seat.
            self.handshake_census_floor = self.last_game["sequence"]
            self.return_waiting = None
            self._update_native_relay()
            if not abandoned:
                self.control.event("native_guest_return_abandoned", guest_id=guest_id)
        if abandoned:
            self.control.event("native_guest_enrollment_abandoned", guest_id=guest_id)
        elif not intentional:
            if self.last_game.get(NATIVE_RESIDENT_HOST_STATUS) is True and member.binding:
                self.queue_resident_guest_departure(member.character_id, member.binding.pawn)
            self.control.event("guest_link_lost", guest_id=guest_id, grace_seconds=self.members.grace_seconds)

    def authenticated_guest(self, guest_id: str) -> tuple[str, str] | None:
        member = self.members.get(guest_id)
        if member and member.disconnected_at is None:
            return member.role, member.character_id
        return None

    def departure_participants(self, roles: dict[str, str]) -> frozenset[str]:
        return frozenset(member.character_id for member in self.members.members
                         if member.disconnected_at is None and roles.get(member.role) == member.character_id)

    def native_request_peers(self) -> Iterator[str]:
        return (member.guest_id for member in self.members.members
                if member.ready and member.disconnected_at is None)

    def snapshot_for_guest(self, guest_id: str, role: str, world_start_only: bool = False) -> dict:
        result = super().snapshot_for_guest(guest_id, role, world_start_only)
        if guest_id in self.returning_guests:
            pending = self.enrollment.pending
            owns_reservation = pending is not None and pending.guest_id == guest_id
            member = self.members.get(guest_id)
            # The native connection consumes its reservation before save attachment completes.
            # Keep that guest's join open while the host is attaching the exact pawn.
            attaching = member is not None and member.disconnected_at is None and member.binding is not None
            result["travel_in_progress"] = bool(self._return_block_reason()) or not (owns_reservation or attaching)
            if owns_reservation and not result["travel_in_progress"]:
                result["native_return_reservation"] = pending.id
                result["native_return_retry_allowed"] = self.return_waiting == pending.id
        return result

    def guest_request(self, guest_id: str, request: dict):
        if request.get("action") == "retry-native-return":
            return self._request_return_retry(guest_id, request)
        return super().guest_request(guest_id, request)

    async def _request_return_retry(self, guest_id: str, request: dict) -> dict:
        pending = self.enrollment.pending
        if (set(request) != {"action", "zone_epoch", "reservation"} or request["zone_epoch"] != self.zone_epoch
                or type(request["reservation"]) is not int or not pending or pending.guest_id != guest_id
                or pending.id != request["reservation"] or not self.authenticated_guest(guest_id)
                or self.return_waiting != pending.id or self._return_block_reason() or self.return_retry_request):
            return {"ok": False, "error": "native_return_retry_unavailable"}
        future = asyncio.get_running_loop().create_future()
        queued = (pending.id, self.last_game["sequence"], future)
        self.return_retry_request = queued
        try:
            return await asyncio.wait_for(future, timeout=5)
        except TimeoutError:
            return {"ok": False, "error": "native_return_retry_census_timeout"}
        finally:
            if self.return_retry_request is queued:
                self.return_retry_request = None

    def roles(self) -> dict[str, str]:
        return self.members.roles()

    def role_pawn(self, role: str) -> tuple[str, object | None]:
        if role == "host":
            return "local", None
        observation = self.members.match_pawns(self.last_game).get(role)
        return (observation.alias, observation.binding) if observation else ("", None)

    def native_recipients(self) -> dict[str, dict]:
        return self.members.native_recipients(self.last_game)

    def _public_roster(self):
        names = {}
        recipients = self.members.native_recipients(self.last_game, pawn_names=names)
        if lead := self.last_game.get("pawns", {}).get("local", {}).get("name"):
            names["host"] = lead
        return names, recipients

    def authoritative_pawns(self, roles: dict[str, str]) -> dict[str, dict]:
        if time.monotonic() - self.last_seen > POSITION_MAX_AGE:
            return {}
        result = {}
        lead = _pawn(self.last_game, "local")
        if lead and None not in lead["location"]:
            result["host"] = lead
        for role, observation in self.members.match_pawns(self.last_game).items():
            if role in roles:
                result[roles[role]] = _pawn(self.last_game, observation.alias)
        return result

    def travelling_guests(self) -> dict[str, dict]:
        return {role: _pawn(self.last_game, observation.alias)
                for role, observation in self.members.match_pawns(self.last_game).items()}

    def begin_zone_guests(self, transport) -> None:
        self.members.begin_travel()
        self.native_handshake = None
        self.handshake_census_floor = None
        self.return_waiting = None
        self.return_retried.clear()
        if transport:
            transport.restrict_game_routes(set())

    async def reopen_zone_guests(self, transport, roles: dict[str, str], prior: dict[str, dict], *,
                                 committed: dict[str, dict] | None = None) -> None:
        if committed is not None:
            states = {entry["character_id"]: entry["state"] for entry in self.store.status()["characters"]}
            if set(committed) != set(roles.values()) - {"host"} or any(
                states.get(character, {}).get("native_guest_save") != frame for character, frame in committed.items()
            ):
                raise RuntimeError("A returning guest no longer owns its committed source generation")
        if transport:
            await transport.refresh_game_routes()
        if committed is None:
            states = {entry["character_id"]: entry["state"] for entry in self.store.status()["characters"]}
        self.returning_guests.clear()
        for member in self.members.members:
            member.restore = {}
            member.spawn_near_host = True
            if member.role in roles:
                state = states[member.character_id]
                frame = committed[member.character_id] if committed is not None else state.get("native_guest_save")
                if frame:
                    member.restore["native_guest_save"] = frame
                elif appearance := state.get("creator_appearance"):
                    member.restore["creator_appearance"] = appearance
                    if profile := state.get("creator_profile"):
                        member.restore["creator_profile"] = profile
                health = prior.get(member.role, {}).get("health")
                if health is not None and committed is None:
                    member.restore["health"] = health
                self.returning_guests.append(member.guest_id)
        self._reserve_next_return()

    def _reserve_next_return(self) -> None:
        returning = [member for identifier in self.returning_guests
                     if (member := self.members.get(identifier)) is not None and not member.ready]
        self.returning_guests = [member.guest_id for member in returning]
        connected = [member for member in returning if member.disconnected_at is None]
        if not self.enrollment.pending and not self._return_block_reason():
            self.handshake_census_floor = None
            for member in connected:
                if member.binding is None:
                    result = self.members.reserve_returning(member.guest_id, self.last_game)
                    if result.state == "reserved" and result.reservation and member.guest_id not in self.return_retried:
                        self.return_waiting = result.reservation.id
                    break
        self.awaiting_zone_guest = connected[0].character_id if connected else None
        self._update_native_relay()

    async def _expire_native_handshake(self, result, transport) -> None:
        reservation, deadline = result.reservation, self.native_handshake
        now = time.monotonic()
        if (result.state != "pending" or not reservation or reservation != self.enrollment.pending
                or deadline is None or deadline[0] != reservation.id or now < deadline[1]
                or now - self.last_seen > POSITION_MAX_AGE):
            return
        if result.reason not in ("awaiting_new_connection", "awaiting_new_pawn"):
            return
        identifier = reservation.guest_id
        returning = identifier in self.returning_guests
        member = self.members.get(identifier)
        if member is None:
            return
        self.enrollment.cancel(reservation.id)
        # A new reservation needs a later, clean stock census. A half-open
        # Unreal connection can outlive the closed control route.
        self.handshake_census_floor = self.last_game["sequence"]
        if returning:
            self.returning_guests.remove(identifier)
            self.returning_guests.append(identifier)
        elif not member.entered and member.disconnected_at is None:
            self.members.disconnect(identifier, intentional=True)
        self._update_native_relay()
        event = "native_guest_return_timed_out" if returning else "native_guest_enrollment_timed_out"
        with contextlib.suppress(OSError):
            self.control.event(event, guest_id=identifier, driver=reservation.driver, stage=result.reason)
        await transport.abort_guest_route(identifier)

    async def _refresh_pending_return(self, result, transport) -> None:
        reservation = result.reservation
        handshake = self.native_handshake
        now = time.monotonic()
        self.return_waiting = None
        if (result.state == "pending" and result.reason == "awaiting_new_connection" and reservation
                and handshake is not None and handshake[0] == reservation.id and now < handshake[1]
                and reservation.guest_id in self.returning_guests and reservation.guest_id not in self.return_retried
                and not self._return_block_reason() and not self.stopping
                and now - self.last_seen <= POSITION_MAX_AGE):
            self.return_waiting = reservation.id
        queued = self.return_retry_request
        if not queued:
            return
        identifier, prior_sequence, future = queued
        if future.done():
            return
        if self.return_waiting != identifier:
            future.set_result({"ok": False, "error": "native_return_retry_unavailable"})
        elif self.last_game["sequence"] > prior_sequence:
            assert reservation is not None
            try:
                await transport.refresh_guest_game_route(reservation.guest_id)
            except OSError:
                if not future.done():
                    future.set_result({"ok": False, "error": "native_return_retry_route_unavailable"})
                return
            if self.enrollment.pending != reservation or self.native_handshake != handshake:
                if not future.done():
                    future.set_result({"ok": False, "error": "native_return_retry_unavailable"})
                return
            # The second stock connection attempt starts on a new socket.
            # Keep its one retry bounded without inheriting the old deadline.
            self.native_handshake = identifier, time.monotonic() + NATIVE_HANDSHAKE_TIMEOUT
            self.return_retried.add(reservation.guest_id)
            self.return_waiting = None
            self.control.event("native_guest_return_route_refreshed", guest_id=reservation.guest_id,
                               driver=reservation.driver, reservation=identifier, zone_epoch=self.zone_epoch)
            if not future.done():
                future.set_result({"ok": True})

    def should_keep_native_scope(self) -> bool:
        return True

    def game_link_connected(self, transport) -> bool:
        return any(transport.connected(member.guest_id) for member in self.members.members)

    def checkpoint_guest_changes(self, status: dict, guest_records: dict[str, dict]) -> dict[str, dict]:
        leases = {lease["character_id"] for lease in status["leases"]}
        frames = {entry["character_id"]: entry["state"].get("native_guest_save") for entry in status["characters"]}
        members = {member.role: member for member in self.members.members}
        changes = {}
        for role, observation in self.members.match_pawns(self.last_game).items():
            member = members[role]
            if not member.ready or member.character_id not in leases:
                continue
            state = _pawn(self.last_game, observation.alias)
            frame = guest_records.get(member.character_id) or frames.get(member.character_id)
            if frame:
                if frame["character_id"] != member.character_id:
                    raise RuntimeError("The native save belongs to a different guest")
                state["native_guest_save"] = frame
            changes[member.lease_id] = state
        return changes

    def guest_capture_targets(self) -> dict[str, str]:
        targets = {}
        participants = self.members.match_pawns(self.last_game)
        for member in self.members.members:
            observation = participants.get(member.role)
            if not member.ready or not observation:
                continue
            pawn = observation.binding.pawn
            scope = self.last_game.get("native_guest_save_members", {}).get(pawn)
            if not scope or scope["state"] != "bound":
                raise RuntimeError("An enrolled native guest has no independent save scope")
            targets[member.character_id] = pawn
        return targets

    def guest_lease_ids(self) -> dict[str, str]:
        return {member.character_id: member.lease_id for member in self.members.members}

    async def _place_member(self, bridge, member, observation, *, near_host: bool):
        area = self.last_game["map"]
        if area == SLATE and self.dream_isolated(self.last_game):
            return await bridge.command("native-dream-place-guest", observation.binding.pawn, timeout=5)
        saved = member.restore
        if not near_host and saved.get("map") == area and saved.get("location"):
            with contextlib.suppress(RuntimeError, TimeoutError):
                restored = await bridge.restore(member.role, dict(saved, health=None), binding=observation.binding)
                if restored:
                    return restored
        lead = _pawn(self.last_game, "local")
        if not lead or None in lead["location"]:
            raise RuntimeError("The host has no safe guest arrival position")
        if math.dist(lead["location"], observation.pawn["location"]) <= party.INTERACT_RANGE:
            return self.last_game
        recovery = self.last_game.get("native_roster_spawn", {})
        arrived = recovery.get("location", [])
        binding = observation.binding
        if (tuple(recovery.get(field) for field in ("map", "connection", "controller", "pawn"))
                == (area, binding.connection, binding.controller, binding.pawn)
                and len(arrived) == 3 and None not in arrived
                and math.dist(arrived, observation.pawn["location"]) <= 120
                and math.dist(lead["location"], observation.pawn["location"]) <= 1200):
            return self.last_game
        first = int(member.role.removeprefix("guest") or "1") - 1
        failure = "no placement acknowledgment"
        for candidate in guest_arrival_positions(lead["location"], first):
            try:
                restored = await bridge.restore(member.role, {"location": candidate}, binding=observation.binding)
                if restored:
                    placed = self.members.match_pawns(restored).get(member.role)
                    if placed and math.dist(lead["location"], placed.pawn["location"]) <= party.INTERACT_RANGE:
                        return restored
            except (RuntimeError, TimeoutError) as error:
                failure = str(error)
        raise RuntimeError(f"No safe spawn is available for the exact guest ({failure})")

    async def _attach_member(self, bridge, member, observation) -> None:
        binding = observation.binding
        health = member.restore.get("health")
        formatted_health = str(health) if type(health) in (int, float) and math.isfinite(health) else "-"
        if not await self.bind_guest_save(bridge, binding.pawn, member.character_id, member.restore, formatted_health,
                                          binding=binding, role=member.role, near_host=member.spawn_near_host):
            return
        if not self.resident_native_host:
            snapshot = await self._place_member(bridge, member, observation, near_host=member.spawn_near_host)
            self.last_game, self.last_seen = snapshot, time.monotonic()
        self.members.mark_ready(member.guest_id, binding)
        party.add_player(self.party, member.character_id)
        self.control.event("guest_pawn_ready", character_id=member.character_id, role=member.role, pawn=binding.pawn)

    def _schedule_guest_return(self, member: PartyMember, pawn: str) -> None:
        if self.resident_native_host:
            self.queue_resident_guest_departure(member.character_id, pawn)
        if member.disconnected_at is None:
            member.spawn_near_host = True
            if member.guest_id not in self.returning_guests:
                self.returning_guests.append(member.guest_id)

    def _observe_enrollment(self):
        result = self.members.observe(self.last_game)
        for binding in result.departed:
            if member := self.members.get(binding.guest_id):
                self._schedule_guest_return(member, binding.pawn)
        if result.departed:
            self._update_native_relay()
        return result

    async def observe(self, bridge, transport) -> None:
        self.relay = transport
        self.observe_host_frame(bridge.snapshot())
        party.add_player(self.party, "host")
        result = self._observe_enrollment()
        if self.handshake_census_floor is not None and result.state in ("blocked", "aborted"):
            self.handshake_census_floor = max(self.handshake_census_floor, self.last_game["sequence"])
        if await self.recover_joining_pawn(bridge, transport, result):
            result = self._observe_enrollment()
        await self._refresh_pending_return(result, transport)
        await self._expire_native_handshake(result, transport)
        if result.state == "bound":
            binding = result.assignment
            self.control.event("native_guest_enrolled", guest_id=binding.guest_id, driver=binding.driver,
                               connection_id=binding.connection_id, pawn=binding.pawn)
        elif result.reason == "known_connection_missing":
            for member in self.members.members:
                if member.binding:
                    pawn = member.binding.pawn
                    if self.members.forget_departed(member.guest_id, self.last_game).state == "released":
                        self._schedule_guest_return(member, pawn)
        if result.state == "aborted" and result.reservation:
            identifier = result.reservation.guest_id
            self.control.event("native_guest_enrollment_aborted", guest_id=identifier, reason=result.reason)
            await transport.abort_guest_route(identifier)
        await self._retire_expired_guests(transport)
        participants = self.members.match_pawns(self.last_game)
        for member in self.members.members:
            observation = participants.get(member.role)
            if member.ready and member.disconnected_at is not None and member.binding is not None:
                # The stock command checks the exact seat. Pawn telemetry can
                # disappear before the old connection releases its trade window.
                await self._release_disconnected_trades(bridge, member, member.binding)
            if observation and member.ready and member.disconnected_at is not None:
                await self.retain_disconnected_guest(bridge, member.guest_id, member.character_id, observation.binding.pawn)
                await self._release_replaced_game_route(transport, member)
            if observation and not member.ready and member.disconnected_at is None:
                try:
                    await self._attach_member(bridge, member, observation)
                except (OSError, RuntimeError, ValueError) as error:
                    self.control.event("native_guest_attachment_failed", character_id=member.character_id,
                                       reason=str(error)[:256])
                    # Abort only the joining peer. Leave retirement to the native
                    # census so a second admission cannot reuse an occupied pawn.
                    await transport.abort_guest_route(member.guest_id)
        self._reserve_next_return()

    async def _release_disconnected_trades(self, bridge, member, binding):
        game = self.last_game
        area, save = game.get("map"), game.get("save_scope")
        departure = member.disconnected_at
        if (not self.resident_native_host or self.transitioning or self.stopping
                or game.get("state") != "hosting" or not area or not save
                or departure is None or member.binding != binding
                or self.released_trade_seats.get(member.guest_id) == binding):
            return
        try:
            await bridge.command(native_trade_screen.PRESENCE, area, binding.pawn, save, binding.connection,
                                 "release", timeout=.25, update_status=False, skip_if_busy=True)
        except (OSError, RuntimeError, ValueError):
            return  # A still-bound, disconnected seat is checked again on the next observation.
        if (self.members.get(member.guest_id) is member
                and member.disconnected_at == departure and member.binding == binding):
            self.released_trade_seats[member.guest_id] = binding

    async def _release_replaced_game_route(self, transport: link.HostLink, member: PartyMember) -> None:
        if (not self.resident_native_host or self.stopping or self.native_checkpoint_unsafe
                or self._return_block_reason()
                or not member.runtime_id or member.disconnected_at is None or member.binding is None):
            return
        if self.party["wipe"] is not None and not self.resident_wipe.accepts_replacement(member.character_id):
            return
        pending = self.guest_runtime_replacements.get(member.guest_id)
        retained = self.pending_guest_saves.get(member.character_id)
        if (not pending or pending.get("route_releasing") or not retained
                or (pending["character_id"], pending["zone_epoch"], pending.get("old_connection_id"), retained[0])
                != (member.character_id, self.zone_epoch, member.binding.connection_id, member.binding.pawn)):
            return
        # The old process may still resume a brief outage until a replacement
        # authenticates and we start closing its endpoint. Once closure starts,
        # either process must wait for Unreal to confirm the native seat is free.
        pending["route_releasing"] = True
        released = False
        try:
            released = await transport.release_guest(member.guest_id, runtime_id=member.runtime_id)
        finally:
            if not released:
                pending.pop("route_releasing")
        if released:
            self.control.event("guest_runtime_old_route_released", **pending)

    async def _retire_expired_guests(self, transport) -> None:
        for member in self.members.expire(self.last_game):
            if self.members.get(member.guest_id) is not None:
                continue
            self.released_trade_seats.pop(member.guest_id, None)
            self.report_guest_runtime_retired(member.guest_id)
            with contextlib.suppress(link.LinkError):
                await transport.release_guest(member.guest_id)

    def deliver_native_deaths(self, bridge) -> None:
        self.pending_native_deaths.extend(bridge.native_deaths())
        if time.monotonic() - self.last_seen > POSITION_MAX_AGE:
            return
        actors = {row["pawn"]: character for character, row in self.native_recipients().items()}
        if lead := self.last_game.get("pawns", {}).get("local", {}).get("name"):
            actors[lead] = "host"
        pending = []
        for slot, operation, pawn in self.pending_native_deaths:
            actor = actors.get(pawn)
            if not actor:
                self.control.event("native_death_rejected", operation_id=operation, reason="pawn_identity_changed")
                continue
            try:
                self.act("host", operation, "native-down", actor, 1000)
            except OSError:
                pending.append((slot, operation, pawn))
            except (RuntimeError, ValueError) as error:
                self.control.event("native_death_rejected", operation_id=operation, reason=str(error))
        self.pending_native_deaths = pending

    async def place_party_in_zone(self, bridge, roles: dict[str, str], arrival: dict) -> None:
        self.last_game, self.last_seen = arrival, time.monotonic()
        for member in self.members.members:
            if member.role not in roles:
                continue
            observation = self.members.match_pawns(self.last_game).get(member.role)
            if not observation:
                raise RuntimeError("A party member could not be verified for same-map placement")
            snapshot = await self._place_member(bridge, member, observation, near_host=True)
            self.last_game, self.last_seen = snapshot, time.monotonic()

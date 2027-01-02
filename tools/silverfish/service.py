"""Run the staged game and coordinate the Direct IP session."""

from __future__ import annotations

import asyncio
import contextlib
import json
import math
import os
import re
import secrets
import time
import uuid
from collections import Counter, deque
from collections.abc import Callable, Iterable
from dataclasses import dataclass
from functools import partial
from itertools import chain
from pathlib import Path

from cryptography.hazmat.primitives import serialization

from . import gameplay_snapshot, guest_request_scope, guest_weapon_profiles, interaction_timing, native_board_contract
from . import (direct_ip, link, matrix_service, native_authored_pickup, native_blue, native_broker, native_computer_board, native_dialogue, native_downed_markers,
               native_dream, native_enemy_loot, native_enemy_shells, native_finite_shop, native_flood_jammer, native_lenny,
               native_gold, native_green, native_guest_armor, native_guest_clock, native_guest_consumable, native_guest_npc, native_guest_stack_drop,
               native_guest_weapon, native_host_save, native_host_stack_drop, native_inventory, native_inventory_death, native_loot, native_matrix, native_meet_broker, native_stash, native_wire_quest,
               native_quest, native_quest_catalog, native_rest, native_rewards, native_shop_view, native_turret_photo,
               native_wipe_view, native_wire_board, native_zone_rejoin, party, wipe)
from .campaign import CHECKPOINT_MAX_BYTES, CampaignError, CampaignFormatError, CampaignStore, DEFAULT_RECONNECT_GRACE, DELETED
from . import native_npc_barter, native_resident_barter, native_resident_barter_guest, native_spratt, native_spratt_fixture
from . import native_resident_sewer, native_trade_screen
from .authored_routes import AUTHORED_ROUTES, MAPS as EXPANDED_MAPS, AuthoredRoute
from .authored_world_view import WORLD_VIEW_ACTORS
from . import native_map_preflight
from .control import Control, report_fault, start_background_worker, stop_background_workers
from .embedded_engine import BRIDGE_ENV, OPT_IN_ENV, EmbeddedEngine, select_save_scope
from .join_admission import (
    CHECKPOINT_PENDING, CHECKPOINT_WAIT, ENROLLMENT_PENDING, ENROLLMENT_WAIT, HOST_MAP_REFUSALS, HOST_MAP_UNAVAILABLE,
    HOST_MAP_UNCONFIRMED, JoinRefused,
)
from .local_bridge import (GUEST_INTERACTION_BROKER, GUEST_INTERACTION_DIALOGUE, GUEST_INTERACTION_MOSBY,
                           GUEST_INTERACTION_SHOP, LocalCommandDeferred, LocalCommandNotSubmitted,
                           LocalCommandReplyUnavailable)
from .native_cube_draw import SOURCES as RANDOM_CUBE_SOURCES
from .native_pickup import NativePickup, STAGED_SHOPS
from . import native_guest_drop, native_guest_drop_projection, native_guest_drop_record
from . import native_crate_outcome, native_world_loot, native_zone_lease
from . import native_guest_melee
from . import native_guest_inventory, native_guest_ui, native_wallet, native_inventory_grant, native_stock_reputation
from . import native_inventory_layout
from . import (native_resident_bags, native_resident_combat, native_resident_consumable, native_resident_dream,
               native_resident_party, native_resident_passives, native_resident_wipe)
from . import native_host_dig, native_host_dig_live, native_host_landmine, native_package_handoff_journal
from . import native_kill_volume
from .native_roster import RosterEnrollment, _census
from .restart_wipe_guard import RestartWipeGuard
from . import native_borough_barter, native_dust_cabinet, native_mindcore, native_mosby_station_view, native_mosby_tape, native_smg_hold
from . import native_cistern_lockpick, native_datasilo_door, native_datasilo_lift, native_mindcore_carry, native_mindcore_view
from . import native_resident_scientist, native_resident_tape
from . import native_sealed_package
from . import native_flashlight, native_ladder, native_lantern, native_stock_door, native_stock_switch
from . import native_stock_quest_journal
from . import native_player_avatar
from . import native_pickup_audio
from . import native_damage_feedback, native_storm_ambience, native_weather_view
from . import native_voice
from . import native_footsteps
from . import party_hud, resident_audio, resident_avatar, resident_avatar_motion
from . import native_anomaly_effects, native_exit_walls
from . import native_destructibles
from . import native_drum_fire
from . import native_weapon_fire_view
from . import native_loose_pickup, native_resident_placed_pickup
from . import native_resident_inventory_drop as resident_drops
from . import native_resident_transport as resident_transport
from . import native_mushrooms, native_critters
from . import native_prop_carry
from . import native_avatar_lean
from . import native_flare
from . import native_stock_enemy_drops
from . import native_host_invitation, native_mindcore_fixture, native_session_exit
from . import native_prototype_drill
from . import native_dead_drop, native_savlo_locker, native_subway_valve
from .travel import (AUTHORED_EXITS, AUTHORED_MAPS, BLACK_OCEAN, BOROUGH, CISTERN, CROSSROADS, DEAD_BRIDGE, GOLD_NEXUS,
                     NOTHING, OBSERVATORY, PLAYTEST_MAPS, SLATE, travel_decision)
from .runtime import (Bridge, MAP, MENU, NATIVE_RESIDENT_GUEST_STATUS, NATIVE_RESIDENT_HOST_STATUS, WORLD_WEATHER_FIELDS, game_environment, launch, native_death_backend, qualified_authored_routes, read_json, spare_udp_port, staged_build,
                      lua_free_native_stage, split_crate_input_outcomes, staged_guest_controls,
                      staged_script, stop_game, verify_loopback_socket, write_json, write_text)
from .udp_ownership import owns_udp_port


PROTOCOL = 3
MENU_HOST_GUEST_LIMIT = 4
MENU_HOST_OPTIONS = {"native_events": True, "native_guest": True, "native_zones": True,
                     "native_zone_walls": True, "expanded_zones": True}
POSITION_MAX_AGE = 3.0
_DEPARTURE_SETTLE_SECONDS = 1.75
_DEPARTURE_OFFER = "native_departure_offer"
_DEPARTURE_READY = "native_departure_ready"
STOCK_ZONE_FADE_SECONDS = 1.0
NATIVE_RUNTIME_RETIRING = "native_runtime_retiring"
# The stock driver can retain a silent connection for 110 seconds.
NATIVE_RUNTIME_RETIREMENT_WAIT = 130.0
NOTHING_VOLUME = f"KillVolume_BP_C {NOTHING}.Nothing_P:PersistentLevel.KillVolume_BP_C_0"
_TIMED_INTERACTIONS = (frozenset({"native-loot-inspect", "native-loot-open", "native-loot-claim", native_crate_outcome.REPORT,
                                  native_authored_pickup.ACTION, native_loose_pickup.CLAIM, native_loot.LOCKPICK,
                                  native_resident_placed_pickup.ACTION, *resident_drops.ACTIONS})
                       if os.environ.get("SILVERFISH_COOP_TITLE_FIXTURES") == "1" else frozenset())
_INTERACTION_CATEGORIES = {
    "native-loot-inspect": "container_inspect",
    "native-loot-open": "container_open",
    native_crate_outcome.REPORT: "container_open",
    native_loot.CLAIM: "pickup",
    native_authored_pickup.ACTION: "pickup",
    native_loose_pickup.CLAIM: "pickup",
    native_resident_placed_pickup.ACTION: "pickup",
    native_stock_enemy_drops.CLAIM: "pickup",
    native_loot.LOCKPICK: "lockpick",
    native_stock_door.ACTION: "door",
    native_stock_switch.ACTION: "device",
    native_stock_switch.REPORT: "device",
    native_resident_combat.SHOT: "weapon_shot",
    native_resident_combat.RELOAD: "weapon_reload",
    native_resident_combat.CONTACT: "weapon_contact",
    native_resident_combat.MELEE: "melee",
}
_NATIVE_REQUESTS_PER_PASS = 3
_NATIVE_REQUEST_CAPACITY = 8
_REQUEST_HANDLER_ERRORS = (AttributeError, LookupError, TypeError)
_NATIVE_REQUEST_PASS_SECONDS = .025
# The wipe coordinator already validates the source or destination visit
# together with its wipe ID. Those acknowledgments drive the transition itself.
_WIPE_TRAVEL_ACTIONS = (native_resident_wipe.CHOOSE, native_resident_wipe.PREPARED,
                        native_resident_wipe.DEPARTED, native_resident_wipe.ARRIVED, native_resident_wipe.RESUMED)
_GUEST_SPRINT_REPORT_AGE = 1.5
_GUEST_MOTION_SPRINT_AGE = resident_avatar_motion.SAMPLE_MAX_AGE
_LOCAL_STOCK_INPUT_BACKLOG = 64
_LOCAL_STOCK_SCOPE_GRACE = 1.5
_LOCAL_STOCK_PICKUP_REQUESTS = 2
_STOCK_OUTCOME_RETRY_REASONS = frozenset((
    "guest_not_active", "native_actions_busy", "game_snapshot_unavailable",
))
_STOCK_PICKUP_RETRY_REASONS = _STOCK_OUTCOME_RETRY_REASONS | {
    native_resident_placed_pickup.PENDING, native_resident_placed_pickup.BRIDGE_BUSY, resident_drops.PENDING,
    "native_loot_bridge_busy", "native_placed_pickup_owner_unavailable",
}
_STOCK_POWER_RETRY_REASONS = _STOCK_OUTCOME_RETRY_REASONS | {
    native_stock_switch.REPORT_BUSY, native_stock_switch.LATCH_PENDING,
}
_STOCK_REVIVE_RETRY_REASONS = _STOCK_OUTCOME_RETRY_REASONS | {
    "actor_unavailable", "native_resident_party_visit_unavailable", "native_transaction_busy",
}
# Cap early refreshes during bursts without changing the ordinary snapshot fallback.
_GAMEPLAY_CHANGE_INTERVAL = link.STATE_INTERVAL
_TRAVEL_REPORT_RETRY = .25
GUEST_NATIVE_ACTIONS = ("native-pickup", "native-shop-buy", "native-quest-start", "native-quest-turnin", "native-quest-list",
                        native_dialogue.OPEN, native_dialogue.CHOOSE, native_borough_barter.ACTION, native_borough_barter.CRAFT_ACTION,
                        native_borough_barter.CRAFT_PREFLIGHT,
                        *native_mosby_tape.PREFLIGHTS, *native_mosby_tape.CONVERSIONS, native_mosby_tape.READINGS_PREFLIGHT,
                        native_mindcore.PREFLIGHT, native_mindcore.UPLOAD,
                        native_prototype_drill.PREFLIGHT,
                        native_board_contract.CATALOG, native_broker.INTERACT, native_wire_quest.PREFLIGHT, native_turret_photo.PREFLIGHT,
                        native_turret_photo.CAPTURE, native_turret_photo.BOARD_LIST, native_turret_photo.SHUTTER,
                        native_turret_photo.STOCK_SHUTTER,
                        *native_computer_board.PREFLIGHTS, *native_flood_jammer.PREFLIGHTS, native_meet_broker.PREFLIGHT,
                        native_subway_valve.PREFLIGHT, native_subway_valve.ACTIVATE,
                        "native-inventory-list", native_inventory.SPLIT, native_inventory.MERGE,
                        native_inventory.TAKE_AMMO, native_inventory.SORT,
                        native_inventory.STORE_EQUIPMENT, native_inventory.UNEQUIP,
                        native_stash.LIST, native_stash.MOVE,
                        native_guest_ui.ACTION, native_guest_inventory.ACTION, native_inventory_layout.ACTION,
                         native_resident_consumable.ACTION, native_resident_passives.ACTION, native_sealed_package.ACTION,
                         native_stock_quest_journal.PHOTO, native_stock_quest_journal.DIALOGUE,
                         native_stock_quest_journal.DIALOGUE_TURNIN,
                         native_flare.RESIDENT, *native_resident_combat.ACTIONS,
                        native_wallet.REPORT, native_inventory_grant.REPORT,
                        "native-loot-inspect", "native-loot-open", "native-loot-claim", native_loot.LOCKPICK, native_crate_outcome.REPORT,
                        native_loot.PROJECTION_PERMISSION,
                        *native_loot.PRY_TOOL_ACTIONS.values(),
                        native_stock_door.ACTION, *native_stock_door.PRY_ACTIONS.values(), *native_stock_switch.ACTIONS,
                        native_ladder.ACTION,
                        *native_guest_drop.ACTIONS, *resident_drops.ACTIONS,
                        "native-wipe-items", native_resident_bags.RECOVER, native_resident_bags.PAGE,
                        *native_finite_shop.ACTIONS, native_trade_screen.PRESENCE, native_npc_barter.OPEN, native_npc_barter.EXCHANGE,
                        *native_resident_barter.ACTIONS, native_resident_sewer.ACTION,
                        native_authored_pickup.ACTION, native_loose_pickup.CLAIM, native_enemy_loot.CLAIM, native_stock_enemy_drops.CLAIM,
                        native_resident_placed_pickup.ACTION, native_broker.RESIDENT_INTERACT, native_broker.RESIDENT_ACCEPT,
                        native_mushrooms.CLAIM, native_critters.ACTION,
                        native_prop_carry.ACTION, native_flare.ACTION,
                        *native_guest_weapon.GUEST_ACTIONS, native_guest_weapon.SELECT_EQUIPMENT,
                        native_guest_weapon.SET_FIRE_MODE,
                        *native_guest_consumable.RESULT, native_guest_consumable.COOKED_MEAL, native_guest_melee.SWING, native_guest_melee.INPUT,
                        native_guest_melee.CONTACT_REPORT,
                        native_host_dig_live.GUEST_ACTION,
                        native_host_dig_live.COLLECT,
                        native_guest_armor.ACTION, native_guest_armor.HELMET_ACTION)
TRANSPORT_FIXTURES = ("stardust", "fruiting-stardust", "green", "blue", "red", "gold", "purple", "teleport-cube")
CUBE_RESULTS = {"inspect": ("present", "absent"), "debit": ("removed", "absent"),
                "seed": ("seeded", "present"), "use-probe": ("requested",), "action-probe": ("requested",)}
STARDUST_RESULTS = {"inspect": ("present", "absent"), "seed": ("seeded", "present"),
                    "debit": ("removed", "decremented", "already_debited"),
                    "restore": ("restored", "present"), "use-probe": ("requested",)}
DRAW_CUBES = resident_transport.DRAW_CUBES


def _identity(directory: Path):
    file = directory / "host-identity.json"
    if file.exists():
        record = read_json(file, limit=32_768)
        return link.load_server_identity(record["certificate"], record["private_key"])
    identity = link.make_server_identity()
    private_key = identity.private_key.private_bytes(
        serialization.Encoding.PEM, serialization.PrivateFormat.PKCS8, serialization.NoEncryption(),
    ).decode("ascii")
    write_json(file, {"certificate": identity.certificate_pem, "private_key": private_key})
    return identity


def _pawn(state: dict, role: str) -> dict:
    pawn = state.get("pawns", {}).get(role)
    if not pawn:
        return {}
    health = pawn["health"]
    return {"map": state["map"], "location": pawn["location"],
            "health": max(0, health) if health is not None else None}


def _zone_loading_cue(frame: dict, destination: str, seat: str) -> bool:
    proof = frame.get("native_zone_loading_cue", {})
    return (proof.get("destination"), proof.get("seat"), proof.get("dispatched")) == (destination, seat, True)


async def _start_zone_loading(bridge: Bridge, control: Control, destination: str, seat: str,
                              *, source: str | None = None) -> bool:
    arguments = (destination, source) if source is not None else (destination,)
    try:
        frame = await bridge.command("native-zone-loading-start", *arguments, timeout=2)
    except (OSError, RuntimeError, ValueError):
        return False
    covered = frame.get("native_zone_loading_cover") == destination and (source is None or frame.get("map") == source)
    control.event("zone_transition_presentation", destination=destination, seat=seat,
                  cue=_zone_loading_cue(frame, destination, seat), covered=covered)
    return covered


@dataclass(frozen=True)
class GuestLeave:
    character: str
    pawn: str
    operation: str
    epoch: str
    revision: int
    expires: float

    def receipt(self, session: str) -> dict:
        return {"session_id": session, "zone_epoch": self.epoch, "character_id": self.character,
                "operation_id": self.operation, "revision": self.revision}


@dataclass(frozen=True)
class _GuestRetentionFailure:
    visit: tuple[str, str, str | None, str]
    retry_after_sequence: int | None


def guest_arrival_positions(point: list[float], first: int = 0):
    x, y, z = point
    offsets = ((110, 0), (-110, 0), (0, 110), (0, -110))
    for height in (0, 50, 100):
        for dx, dy in offsets[first:] + offsets[:first]:
            yield [x + dx, y + dy, z + height]


def pending_cube(state: dict) -> tuple[str, dict] | None:
    pending = [(cube, receipt) for cube, module in (("gold", native_gold), ("blue", native_blue), *DRAW_CUBES.items())
               if (receipt := module.ledger(state)["pending"])]
    if len(pending) > 1:
        raise ValueError("The campaign has two pending item transports")
    return pending[0] if pending else None


def verify_travel_checkpoint(world: dict) -> None:
    """Reject world and transport pairs that cannot be resumed together."""
    try:
        state = party.load_party(world.get("party"))
        cube, matrix, dream = pending_cube(state), native_matrix.pending(state), native_dream.visit(state)
    except (KeyError, TypeError, ValueError) as error:
        raise CampaignFormatError("Invalid transport state in the campaign checkpoint") from error
    if sum(trip is not None for trip in (cube, matrix, dream)) > 1:
        raise CampaignFormatError("A checkpoint contains multiple committed transport events")
    area = world.get("map")
    if area is not None and not isinstance(area, str):
        raise CampaignFormatError("The campaign checkpoint has an invalid map")
    if cube and area != cube[1]["source"]:
        raise CampaignFormatError("The committed item travel does not match the checkpoint map")
    if matrix and area != matrix["source"]:
        raise CampaignFormatError("The committed Matrix trip does not match the checkpoint map")
    if dream:
        recovery_map = dream["source"] if dream["phase"] == "departing" else dream["destination"]
        if area != recovery_map:
            raise CampaignFormatError("The Stardust visit does not match the checkpoint map")
    elif area in native_dream.PROFILES:
        raise CampaignFormatError("A Stardust zone requires its active visit in the checkpoint")


def checkpoint_seed(world: dict) -> int | None:
    value = world.get("native_observation", {}).get("native_scene", {}).get("instance_seed")
    if type(value) in (int, float) and -2147483648 <= value <= 2147483647 and value == int(value):
        return int(value)
    return None


async def project_players(bridge: Bridge, game: dict, public: dict, *, client: bool, viewer_role: str = "guest") -> None:
    """Apply authority decisions to Unreal and the guest's movement prediction."""
    pawns = game.get("pawns", {})
    exact_names = public.get("native_pawns")
    for role, player in public.get("players", {}).items():
        local = role == (viewer_role if client else "host")
        if client and not local and native_downed_markers.KEY in public:
            continue
        if exact_names is not None:
            name = pawns.get("local", {}).get("name") if local else exact_names.get(role)
            bridge_role = next((alias for alias, body in pawns.items() if name and body.get("name") == name), None)
            operation, target = "player-state-exact", name
        else:
            bridge_role = "local" if local else "guest"
            operation, target = "player-state", bridge_role
        if bridge_role not in pawns:
            continue
        expected = "downed" if player["downed"] else "standing"
        actual = game.get("player_effects", {}).get(bridge_role, {}).get("state")
        if actual != expected:
            await bridge.command(operation, target, expected, timeout=3)


def _set_host_dig_heartbeat(bridge: Bridge, timestamp: int) -> bool:
    inbox = bridge.local_bridge
    if inbox is not None and inbox.host_dig_heartbeat_available:
        return inbox.publish_host_dig_heartbeat(timestamp)
    path = bridge.directory / native_host_dig_live.HEARTBEAT
    if timestamp:
        write_text(path, f"{timestamp}\n")
    else:
        path.unlink(missing_ok=True)
    return True


@dataclass(frozen=True, slots=True)
class NativeGuestRequest:
    guest_id: str
    request: dict
    response: asyncio.Future
    identity: tuple[str, str]
    lease: str
    visit: tuple[str, str | None, str | None, str | None]
    transport_current: Callable[[], bool] | None


@dataclass(frozen=True, slots=True)
class BlackStoneCheckpoint:
    visit: str
    scope: tuple[str, str | None, str | None, str | None]
    guid: str
    entry: str
    picked_at: float


class NativeRequestQueue:
    """Bound the shared FIFO while reserving room for each ready guest's input."""

    def __init__(self, peers: Callable[[], Iterable[str]]):
        self._peers = peers
        self._pending: deque[NativeGuestRequest] = deque()

    def put_nowait(self, entry: NativeGuestRequest) -> None:
        self._pending = deque(request for request in self._pending if not request.response.done())
        queued = Counter(request.guest_id for request in self._pending)
        reserved = sum(max(0, _LOCAL_STOCK_PICKUP_REQUESTS - queued[peer])
                       for peer in self._peers() if peer != entry.guest_id)
        if len(self._pending) >= _NATIVE_REQUEST_CAPACITY - reserved:
            raise asyncio.QueueFull
        self._pending.append(entry)

    def get_nowait(self) -> NativeGuestRequest:
        while self._pending:
            entry = self._pending.popleft()
            if not entry.response.done():
                return entry
        raise asyncio.QueueEmpty

    def empty(self) -> bool:
        return not self._pending

    def qsize(self) -> int:
        return len(self._pending)


@dataclass
class DepartureReports:
    epoch: str
    nonce: str
    participants: frozenset[str]
    pending: set[str]
    interrupted: bool = False


class Host:
    map_preflight: native_map_preflight.Preflight | None = None
    departure_reports: DepartureReports | None = None
    _native_checkpoint_unsafe = False
    _checkpoint_guard_scope: guest_request_scope.GuestRequestScope | None = None

    def __init__(self, store: CampaignStore, control: Control, game_build: str, identity,
                 bind: str, port: int, fixtures: bool, death_rules: dict | None, *,
                 native_backend: str | None, native_events: bool, native_guest: bool, native_zones: bool = False,
                 authored_zones: bool = False, native_zone_walls: bool = False,
                 native_profile: native_host_save.Profile | None = None,
                 verify_native_roster: bool = False, persist_native_guest: bool = False, matrix_supported: bool = False,
                 world_flush_supported: bool = False, expanded_zones: bool = False, exact_guest_binding: bool = False,
                 native_shop_view: bool = False, native_loot_input: bool = False, guest_regen: bool = False,
                 guest_sickness: bool = False, broker_input: bool = False, wipe_view_enabled: bool = False, guest_mre: bool = False,
                 wire_board_enabled: bool = False, host_camera_input: bool = False, native_guest_controls: bool = False,
                 dialogue_enabled: bool = False, mosby_dialogue_enabled: bool = False, guest_held_fire: bool = False,
                 mosby_station_enabled: bool = False, shopkeep_dialogue_enabled: bool = False, mama_dialogue_enabled: bool = False,
                 native_dead_bridge_enemy_loot: bool = False, host_dig_live: bool = False, host_dig_live_fixture: bool = False,
                 mindcore_view_enabled: bool = False, sewer_dialogue_enabled: bool = False):
        self.store = store
        self.control = control
        self.game_build = game_build
        self.identity = identity
        self.bind = bind
        self.port = port
        self.guest = None
        self.guest_pawn = None
        self.last_game = {}
        self.stopping = False
        self._resident_travel_source: tuple[str, str] | None = None
        self.last_seen = 0.0
        self.fixtures = fixtures
        self.native_backend = native_backend
        self.native_events = native_events
        self.native_guest = native_guest
        self.native_zones = native_zones
        self.native_guest_controls = native_guest_controls and native_guest and native_zones and native_backend == "cpp"
        self.smg_holds = native_smg_hold.Authority(self) if guest_held_fire and self.native_guest_controls else None
        self.melee_input = native_guest_melee.AuthorityInput(self) if self.native_guest_controls else None
        self.mindcore_carry = (native_mindcore_carry.Authority(self)
                               if native_guest and native_zones and native_backend == "cpp" else None)
        self.stack_drop_projection = native_guest_drop_projection.Projection()
        self.world_loot = native_world_loot.Projection()
        self.stock_drop_publication = native_stock_enemy_drops.Publication()
        self.prop_carry = native_prop_carry.Host(self)
        self.prop_carry_bridge = None
        self.loose_pickups = native_loose_pickup.Visibility()
        self.resident_placed_pickups = native_resident_placed_pickup.HostClaims()
        self.resident_drops = resident_drops.HostDrops()
        self.resident_drop_inputs = deque()
        self.resident_crate_press = None
        self.resident_crate_seen = (None, 0)
        self.resident_crate_replenishment = native_loot.ResidentCrateReplenishment()
        self.resident_placed_inputs = deque(maxlen=_LOCAL_STOCK_INPUT_BACKLOG)
        self.processed_stock_enemy_drops = set()
        self.stock_drop_input = native_host_stack_drop.HostDropInput()
        self.pickup_audio, self.pickup_playback = native_pickup_audio.PickupAudio(), native_pickup_audio.Playback()
        self.voice_audio, self.voice_playback = native_voice.VoiceQueue(), native_voice.Playback()
        self.resident_audio = resident_audio.Playback(self.pickup_playback, self.voice_playback)
        self.avatar_looks = resident_avatar.HostLooks()
        self.resident_avatar_view = resident_avatar.View()
        self.guest_avatar_aims = {}
        self.guest_avatar_lighters = {}
        self.guest_avatar_visors = {}
        self.guest_flashlights = {}
        self.guest_sprints = {}
        self.guest_motion_sprints = {}
        self.applied_guest_sprints = None
        self.native_zone_walls = native_zone_walls
        self.native_profile = native_profile
        self.persist_native_guest = persist_native_guest
        self.exact_guest_binding = exact_guest_binding
        self.enrollment = RosterEnrollment() if verify_native_roster else None
        self.allowed_maps = AUTHORED_MAPS if authored_zones else PLAYTEST_MAPS
        self.expanded_zones = expanded_zones
        self.native_shop_view = native_shop_view
        self.native_loot_input = native_loot_input
        self.native_dead_bridge_enemy_loot = native_dead_bridge_enemy_loot
        self.enemy_shell_view = native_enemy_shells.ShellView() if native_dead_bridge_enemy_loot else None
        self.guest_regen = guest_regen
        self.guest_sickness = guest_sickness
        self.guest_mre = guest_mre
        self.broker_input = broker_input
        self.wipe_view_enabled = wipe_view_enabled
        self.wire_board_enabled = wire_board_enabled
        self.stock_quest_journal = native_stock_quest_journal.HostView()
        self.resident_quest_rewards = native_rewards.ResidentRewards()
        self.resident_package_handoff = native_package_handoff_journal.ResidentJournal()
        self.board_inventory = native_board_contract.InventoryReceipts()
        self.resident_sealed_packages = native_sealed_package.HostPackages()
        self.resident_party = native_resident_party.HostRecovery()
        self.resident_wipe = native_resident_wipe.HostWipe()
        self.resident_bags = native_resident_bags.HostBags()
        self.resident_barter = native_resident_barter.HostBarter()
        self.resident_sewer = native_resident_sewer.HostSewer()
        self.dialogue_sessions = native_dialogue.DialogueSessions(
            mosby=mosby_dialogue_enabled, shopkeep=shopkeep_dialogue_enabled, mama=mama_dialogue_enabled,
            sewer=sewer_dialogue_enabled,
        ) if dialogue_enabled else None
        self.mosby_station_enabled = mosby_station_enabled
        self.mindcore_view_enabled = mindcore_view_enabled
        self.camera_ready_at = {}
        self.host_camera_input = native_turret_photo.HostCameraInput() if host_camera_input else None
        self.native_host_dig_live = host_dig_live
        self.native_host_dig_live_fixture = host_dig_live_fixture
        self.wipe_view = None
        self.crate_intents = native_loot.OpenIntents()
        self.crate_publication = native_loot.RollPublication()
        if authored_zones and expanded_zones:
            self.allowed_maps |= EXPANDED_MAPS
        self.next_zone_heartbeat = 0.0
        self._zone_roster = None
        self.native_checkpoint_unsafe = False
        self.pending_shop_trade: native_finite_shop.PendingTrade | None = None
        self.shop_trade_history = native_finite_shop.TradeHistory()
        self.pending_board_contract: native_board_contract.PendingContract | None = None
        self.resident_matrix_mutating = None
        self.resident_dream_uncommitted = None
        self.resident_black_stone_checkpoint: BlackStoneCheckpoint | None = None
        self.resident_dream_presenting = False
        # None means clean. Pending host changes record whether they need typed readback.
        self.pending_host_save: bool | None = None
        self.pending_guest_saves: dict[str, tuple[str, dict]] = {}
        self.resident_guest_states: dict[str, tuple[str, dict]] = {}
        self.matrix_supported = matrix_supported
        self.world_flush_supported = world_flush_supported
        self.native_guest_health = None
        self.native_health_readback = None
        self.native_guest_position = None
        self.hazard_origin = None
        self.fall_origin = None
        self.native_pickup = NativePickup()
        self.native_requests = NativeRequestQueue(self.native_request_peers)
        self.native_request_ready = asyncio.Event()
        self.stock_doors = native_stock_door.Interactions()
        self.stock_power = native_stock_switch.HostView()
        self.destructible_roster = native_destructibles.HostRoster()
        self.fixed_explosive_roster = native_anomaly_effects.FixedExplosiveHostView()
        self.gameplay_change_scope = None
        self.gameplay_change_state = None
        self.gameplay_change_avatar_rows = {}
        self.gameplay_change_receipts: dict[str, tuple[tuple, int | None]] = {}
        self.gameplay_change_quest_sources = frozenset()
        self.prepared_guest_leaves: dict[str, GuestLeave] = {}
        self.confirmed_guest_leaves: set[str] = set()
        self.session_stop_reason: str | None = None
        self.pending_native_deaths: list[tuple[str, str, str | None]] = []
        initial_status = store.status()
        self.party = party.load_party(initial_status["world"].get("party"))
        self.restart_wipe_guard = RestartWipeGuard(initial_status) if (
            native_guest and native_zones and native_profile and persist_native_guest and self.enrollment
            and exact_guest_binding
        ) else None
        pending_trips = pending_cube(self.party), native_dream.visit(self.party), native_matrix.pending(self.party)
        if sum(bool(item) for item in pending_trips) > 1:
            raise ValueError("The campaign has overlapping committed item transports")
        self.dream_blockers = None
        self.nothing_overlap_visit = None
        self.bag_projection_key = None
        if death_rules is not None:
            if self.party["wipe"]:
                raise ValueError("Finish the existing party wipe before changing its settings")
            self.party["death_rules"] = death_rules
        self.marker_ready = False
        self.next_projection = 0.0
        self.zone_epoch = uuid.uuid4().hex
        self.runtime_crate_sweep = (self.zone_epoch, ())
        self.gameplay_snapshots = gameplay_snapshot.HostSnapshots()
        self.guest_wallet_receipts = {}
        self.cooked_meal_outcomes = self.zone_epoch, {}
        self.guest_inventory_grants = {}
        self.guest_inventory_snapshots = native_guest_inventory.HostSnapshots()
        self.guest_inventory_layouts = native_inventory_layout.HostLayouts()
        self.guest_personal_consumables = native_resident_consumable.HostConsumables()
        self.guest_passive_ticks = native_resident_passives.HostPassiveTicks()
        self.resident_combat = native_resident_combat.HostCombat()
        self.guest_pickup_revisions = {}
        self.resident_loot_claim_replays = {}
        self.transitioning = False
        self.stock_photo_in_progress = False
        self.loading_zone: str | None = None
        self.zone_fade_from: str | None = None
        self.awaiting_zone_guest = None
        self.expired_characters: set[str] = set()
        self.native_restart_candidate: tuple[int, tuple[str, str], float] | None = None
        self.native_restart_attempted = 0
        self.relay = None
        self.guest_runtime_replacements: dict[str, dict] = {}
        self.guest_disconnect_retention_failures: dict[str, _GuestRetentionFailure] = {}

    def runtime_admission(self, request: dict, character_id: str | None, previous_runtime: str | None,
                          *, disconnected: bool, grace_until: float | None = None) -> dict:
        """Preflight a new process without renewing the disconnected process's native lease."""
        guest_id = request["guest_id"]
        runtime_id = request.get("runtime_id")
        if character_id is None:
            if self.relay is None or self.relay.guest_endpoint(guest_id) is None:
                return {}
            previous_runtime = self.relay.guest_runtime_id(guest_id)
        replacement = self.guest_runtime_replacements.get(guest_id)
        if replacement and replacement["zone_epoch"] != self.zone_epoch:
            self.guest_runtime_replacements.pop(guest_id)
            replacement = None
        if runtime_id == previous_runtime and not (replacement and replacement.get("route_releasing")):
            return {}
        if not runtime_id:
            return {"accepted": False, "reason": "guest_or_character_unavailable"}
        if character_id is None:
            return {"rotate_game_route": True}
        if not disconnected or request["character_id"] != character_id:
            return {"accepted": False, "reason": "guest_or_character_unavailable"}
        try:
            owned = self.store.list_characters(guest_id, request["credential"])
        except CampaignError:
            owned = []
        if not any(saved["character_id"] == character_id for saved in owned):
            return {"accepted": False, "reason": "guest_or_character_unavailable"}
        now = time.monotonic()
        if (grace_until is not None and now < grace_until and self.enrollment
                and now - self.last_seen <= POSITION_MAX_AGE
                and self.enrollment.departure_current(guest_id, character_id, self.last_game)):
            return {"rotate_game_route": True}
        if replacement is None:
            binding = self.enrollment.assignments.get(guest_id) if self.enrollment else None
            proof = {"guest_id": guest_id, "character_id": character_id, "zone_epoch": self.zone_epoch}
            if binding is not None:
                proof["old_connection_id"] = binding.connection_id
            self.guest_runtime_replacements[guest_id] = proof
            self.control.event("guest_runtime_replacement_pending", **proof)
        return {"accepted": False, "reason": NATIVE_RUNTIME_RETIRING}

    def report_guest_runtime_retired(self, guest_id: str, *, keep_departure=False) -> None:
        if self.enrollment and not keep_departure:
            self.enrollment.clear_departure(guest_id)
        self.guest_disconnect_retention_failures.pop(guest_id, None)
        if proof := self.guest_runtime_replacements.pop(guest_id, None):
            self.control.event("guest_runtime_retired", **proof)

    async def retain_disconnected_guest(self, bridge: Bridge, guest_id: str, character: str, pawn: str) -> None:
        if (self.stopping or self.transitioning or self.native_checkpoint_unsafe
                or self.last_game.get("native_guest_save_retention") is not True):
            return
        retained = self.pending_guest_saves.get(character)
        if retained and retained[0] == pawn:
            return
        game = self.last_game
        visit = self.zone_epoch, game["map"], game.get("save_scope"), pawn
        sequence = game.get("sequence")
        previous = self.guest_disconnect_retention_failures.get(guest_id)
        retrying = previous is not None and previous.visit == visit
        if retrying:
            newer_than = previous.retry_after_sequence
            scope = game.get("native_guest_save_members", {}).get(pawn) or game.get("native_guest_save", {})
            if (newer_than is None or type(sequence) is not int or sequence <= newer_than
                    or game.get("state") != "hosting" or (scope.get("state"), scope.get("pawn")) != ("bound", pawn)
                    or not any(row.get("name") == pawn for row in game.get("pawns", {}).values())):
                return
        # A lost reply may already have pinned this detached save. The
        # stock command can safely confirm the same binding once on a newer frame.
        try:
            saved = await native_inventory.retain_guest_save(self, bridge, character, pawn, timeout=1,
                                                             allow_pawn_departure=True)
        except (OSError, RuntimeError, ValueError) as error:
            retryable = isinstance(error, (TimeoutError, LocalCommandNotSubmitted, LocalCommandReplyUnavailable))
            retry_after = sequence if not retrying and retryable and type(sequence) is int else None
            self.guest_disconnect_retention_failures[guest_id] = _GuestRetentionFailure(visit, retry_after)
            with contextlib.suppress(OSError):
                self.control.event("guest_disconnect_retention_unavailable", character_id=character, reason=str(error)[:256])
        else:
            if saved:
                self.guest_disconnect_retention_failures.pop(guest_id, None)
                with contextlib.suppress(OSError):
                    self.control.event("guest_disconnect_save_retained", character_id=character, pawn=pawn)

    def admit_link(self, request: dict, *, direct_enrollment: direct_ip.Enrollment | None) -> dict:
        catalogue = request.get("catalog") is True
        if self.stopping or (self.transitioning and not catalogue):
            return self.admit(request)
        # Admission holds the relay's shared lock. Wait on the guest side so a slow
        # checkpoint leaves the relay lock available for other peers.
        if self.store.checkpoint_in_progress:
            return {"accepted": False, "reason": CHECKPOINT_PENDING}
        guest = request["guest_id"]
        if self.store.is_direct_guest(guest) and (direct_enrollment is None or not direct_enrollment.authorized(guest)):
            return {"accepted": False, "reason": "direct_enrollment_required"}
        return self.admit(request)

    def admit(self, request: dict) -> dict:
        if self.stopping:
            return {"accepted": False, "reason": "host_unavailable"}
        if request["protocol_version"] != PROTOCOL or request["game_build"] != self.game_build:
            return {"accepted": False, "reason": "incompatible_game_or_protocol"}
        # Catalogue links use the campaign store and never reserve a native travel seat.
        if request.get("catalog") is True:
            try:
                self.store.list_characters(request["guest_id"], request["credential"])
            except CampaignError:
                return {"accepted": False, "reason": "guest_unavailable"}
            return {"accepted": True, "game_access": False, "session_id": self.control.generation}
        if self.transitioning:
            return {"accepted": False, "reason": "travel_in_progress"}
        if reason := self.restart_admission_refusal(request, capacity=1):
            return {"accepted": False, "reason": reason}
        if self.guest and self.guest["guest_id"] != request["guest_id"]:
            if self.guest["disconnected"] is None or self.last_game.get("remote_clients", 0):
                return {"accepted": False, "reason": "party_full"}
            if time.monotonic() - self.guest["disconnected"] < DEFAULT_RECONNECT_GRACE:
                return {"accepted": False, "reason": "slot_reserved"}
        if (self.guest and self.guest["character_id"] != request["character_id"]
                and self.last_game.get("remote_clients", 0)):
            return {"accepted": False, "reason": "previous_pawn_still_present"}
        if self.party["wipe"] and request["character_id"] not in self.party["wipe"]["roster"]:
            return {"accepted": False, "reason": "wipe_in_progress"}
        previous = self.guest if self.guest and self.guest["guest_id"] == request["guest_id"] else None
        disconnected_at = previous["disconnected"] if previous else None
        runtime = self.runtime_admission(request, previous["character_id"] if previous else None,
                                         previous.get("runtime_id") if previous else None,
                                         disconnected=disconnected_at is not None,
                                         grace_until=(disconnected_at + DEFAULT_RECONNECT_GRACE
                                                      if disconnected_at is not None else None))
        if runtime.get("accepted") is False:
            return runtime
        if (self.guest and self.guest["disconnected"] is not None
                and time.monotonic() - self.guest["disconnected"] >= DEFAULT_RECONNECT_GRACE):
            return {"accepted": False, "reason": "native_roster_unavailable"}
        enrollment = None
        if self.enrollment:
            enrollment = self.enrollment.reserve(request["guest_id"], request["character_id"], self.last_game)
            if enrollment.state not in ("reserved", "pending", "bound"):
                return {"accepted": False, "reason": "native_roster_unavailable"}
        try:
            active = self.store.activate(request["guest_id"], request["credential"], request["character_id"])
        except CampaignError:
            if enrollment and enrollment.state == "reserved":
                self.enrollment.cancel(enrollment.reservation.id)
            return {"accepted": False, "reason": "guest_or_character_unavailable"}
        saved = active["character"]["state"]
        if request["character_id"] in self.expired_characters:
            saved = {key: saved[key] for key in ("health", "native_guest_save", "creator_appearance", "creator_profile")
                     if key in saved} if self.native_guest else {}
        self.guest = {
            "guest_id": request["guest_id"], "lease_id": active["lease_id"],
            "character_id": active["character"]["character_id"], "disconnected": None,
            "restore": saved, "runtime_id": request.get("runtime_id"),
            "entered": bool(active["resumed"] and previous and previous.get("entered")),
        }
        if not active["resumed"]:
            self.guest_pawn = None
        if previous and runtime.get("rotate_game_route"):
            self.report_guest_runtime_retired(request["guest_id"], keep_departure=True)
        else:
            self.guest_runtime_replacements.pop(request["guest_id"], None)
            self.guest_disconnect_retention_failures.pop(request["guest_id"], None)
        with contextlib.suppress(OSError):
            self.control.event("guest_link_authenticated", guest_id=request["guest_id"],
                               character_id=self.guest["character_id"], resumed=active["resumed"])
        return {"accepted": True, "resumed": active["resumed"],
                "character_id": self.guest["character_id"], "session_id": self.control.generation,
                "zone_epoch": self.zone_epoch, "zone": self.last_game["map"], **runtime}

    def disconnected(self, guest_id: str) -> None:
        if not self.guest or self.guest["guest_id"] != guest_id or self.stopping:
            return
        if self.guest["disconnected"] is not None:
            return
        self.interrupt_departure_reports(self.guest["character_id"])
        if self.consume_guest_leave(guest_id):
            self.store.disconnect(self.guest["lease_id"], grace_seconds=0)
            self.guest["disconnected"] = time.monotonic() - DEFAULT_RECONNECT_GRACE
            self.expired_characters.add(self.guest["character_id"])
            return
        if self.last_game.get(NATIVE_RESIDENT_HOST_STATUS) is True and self.guest_pawn:
            self.queue_resident_guest_departure(self.guest["character_id"], self.guest_pawn)
        self.guest["disconnected"] = time.monotonic()
        self.store.disconnect(self.guest["lease_id"])
        with contextlib.suppress(OSError):
            self.control.event("guest_link_lost", guest_id=guest_id, grace_seconds=DEFAULT_RECONNECT_GRACE)

    def checkpoint(self, proposed_party: dict | None = None, *, native_record: dict | None = None,
                   guest_records: dict[str, dict] | None = None, unleased_states: dict | None = None,
                   require_guest_frames: frozenset[str] = frozenset()) -> int:
        if self.native_profile is not None:
            # Live party mutations are committed with the matching Unreal generations.
            return self.store.revision
        world, changes = self.checkpoint_contents(proposed_party, native_record=native_record,
                                                  guest_records=guest_records, unleased_states=unleased_states,
                                                  require_guest_frames=require_guest_frames)
        return self.store.checkpoint(world, changes, unleased_states=unleased_states)

    async def commit_checkpoint(self, proposed_party: dict | None, *, native_record: dict | None = None,
                                guest_records: dict[str, dict] | None = None, unleased_states: dict | None = None,
                                require_guest_frames: frozenset[str] = frozenset(),
                                retained_guest_changes: dict | None = None) -> int:
        await self.store.wait_for_checkpoint()
        world, changes = self.checkpoint_contents(proposed_party, native_record=native_record,
                                                  guest_records=guest_records, unleased_states=unleased_states,
                                                  require_guest_frames=require_guest_frames,
                                                  retained_guest_changes=retained_guest_changes)
        cleanup = None
        cleanup_error = None
        profile = self.native_profile
        if native_record is not None and profile is not None:
            paths = (self.store.path, self.store.previous_path)

            def prune_generations():
                nonlocal cleanup_error
                try:
                    keep = {entry["slot"] for path in paths for entry in native_host_save.references(read_json(path))}
                    native_host_save.prune(profile, keep)
                except (OSError, KeyError, TypeError, ValueError, CampaignError) as error:
                    cleanup_error = str(error)

            cleanup = prune_generations
        try:
            retained = {"retained_states": retained_guest_changes} if retained_guest_changes else {}
            revision = await self.store.checkpoint_async(world, changes, unleased_states=unleased_states,
                                                         after_commit=cleanup, **retained)
        except asyncio.CancelledError:
            # The disk commit may have completed without its caller applying the
            # proposed party in memory. Shutdown must not overwrite that commit.
            self.native_checkpoint_unsafe = True
            raise
        if cleanup_error is not None:
            with contextlib.suppress(OSError):
                self.control.event("native_host_save_prune_deferred", reason=cleanup_error)
        return revision

    def checkpoint_contents(self, proposed_party, *, native_record, guest_records,
                            unleased_states, require_guest_frames, retained_guest_changes=None) -> tuple[dict, dict]:
        if self.last_game.get("state") != "hosting":
            raise RuntimeError("Wait for the host map to finish loading")
        native_kill_volume.fence(self)
        if native_kill_volume.pending(self.last_game):
            raise RuntimeError(native_kill_volume.PENDING)
        current_map = self.last_game["map"]
        checkpoint_party = self.party if proposed_party is None else proposed_party
        status = self.store.status()
        world = {**status["world"], "map": current_map, "host": _pawn(self.last_game, "local"),
                 "party": native_loot.checkpoint_party(checkpoint_party)}
        if isinstance(self.native_profile, native_host_save.SaveScope):
            world[native_host_save.SCOPE_FIELD] = self.native_profile.id
        verify_travel_checkpoint(world)
        if native_record is not None:
            if native_record["map"] != world["map"]:
                raise RuntimeError("The stock host save belongs to a different campaign map")
            world["native_host_save"] = native_record
        elif world.get("native_host_save", {}).get("map", world["map"]) != world["map"]:
            raise RuntimeError("Capture the stock host save before checkpointing the new map")
        native = self.native_world_state()
        if native:
            key = native_resident_scientist.KEY
            if key in native:
                native[key] = list(native[key])
            world["native_observation"] = native
        fresh = self.last_game.get("native_fresh_campaign", {})
        if fresh.get("state") == "verified" and "native_start_preset" not in world:
            world["native_start_preset"] = {key: value for key, value in fresh.items() if key not in ("working_slot", "state")}
        scene = native.get("native_scene", {})
        level = scene.get("rest_level")
        if self.native_zones and scene.get("active_map") == self.last_game["map"] and level is not None:
            rest = native_blue.saved_rest(level, scene.get("bed"))
            if rest:
                world["native_rest"] = rest
            elif level:
                world.pop("native_rest", None)
        captures = guest_records or {}
        changes = self.checkpoint_guest_changes(status, captures)
        detached = dict(unleased_states or {})
        detached.update({character: state for character, (_, state) in (retained_guest_changes or {}).items()})
        if require_guest_frames:
            previous = {entry["character_id"]: entry["state"].get("native_guest_save") or {} for entry in status["characters"]}
            planned = [state.get("native_guest_save") for state in changes.values()]
            for character in require_guest_frames:
                retained = detached.get(character, {}).get("native_guest_save")
                expected = captures.get(character) or retained
                if (not expected or expected.get("character_id") != character or not expected.get("slot")
                        or expected["slot"] == previous.get(character, {}).get("slot")
                        or (expected not in planned and expected != retained)):
                    raise RuntimeError("The checkpoint would omit a newly modified detached guest save")
        if guard := getattr(self, "restart_wipe_guard", None):
            guard.checkpoint(status, world, set(self.roles().values()), self.native_recipients(),
                             paired=native_record is not None, captures=captures, changes=changes,
                             unleased=detached)
        return world, changes

    def checkpoint_guest_changes(self, status: dict, guest_records: dict[str, dict]) -> dict[str, dict]:
        guest = _pawn(self.last_game, "guest")
        if self.native_guest and self.last_game.get("native_guest_save", {}).get("pawn") != self.guest_pawn:
            guest = {}
        active = self.guest and any(
            lease["character_id"] == self.guest["character_id"] for lease in status["leases"]
        )
        if guest and active and self.guest_pawn:
            character_id = self.guest["character_id"]
            prior = next((entry["state"].get("native_guest_save") for entry in status["characters"]
                          if entry["character_id"] == character_id), None)
            frame = guest_records.get(character_id) or prior
            if frame:
                if frame.get("character_id") != character_id:
                    raise RuntimeError("The native checkpoint belongs to a different guest character")
                guest["native_guest_save"] = frame
        return {self.guest["lease_id"]: guest} if guest and active and self.guest_pawn else {}

    def saved_native_guest(self) -> dict | None:
        if not self.guest:
            return None
        return next((entry["state"].get("native_guest_save") for entry in self.store.status()["characters"]
                     if entry["character_id"] == self.guest["character_id"]), None)

    def guest_capture_targets(self) -> dict[str, str]:
        if (not self.persist_native_guest or not self.native_profile or not self.guest or not self.guest_pawn
                or self.last_game.get("native_guest_save", {}).get("pawn") != self.guest_pawn
                or self.last_game.get("pawns", {}).get("guest", {}).get("name") != self.guest_pawn):
            return {}
        return {self.guest["character_id"]: self.guest_pawn}

    @staticmethod
    def verify_guest_capture(snapshot: dict, source: str, pawn: str, slot: str) -> None:
        proof = snapshot.get("native_guest_save_member_frames", {}).get(pawn) or snapshot.get("native_guest_save_frame", {})
        if (proof.get("state") != "captured" or proof.get("slot") != slot or proof.get("map") != source
                or proof.get("pawn") != pawn or snapshot.get("state") != "hosting" or snapshot.get("map") != source):
            raise RuntimeError("The game did not verify the exact detached guest save generation")

    async def capture_guest_generation(self, bridge: Bridge, pawn: str, character: str) -> dict:
        slot = native_host_save.new_slot()
        source = self.last_game["map"]
        snapshot = await bridge.command("native-guest-save-capture", pawn, slot, timeout=7)
        self.verify_guest_capture(snapshot, source, pawn, slot)
        frame = await asyncio.to_thread(native_host_save.record, self.native_profile, slot, source, flush=True)
        self.last_game = snapshot
        self.last_seen = time.monotonic()
        return dict(frame, character_id=character)

    async def capture_guest_records(self, bridge: Bridge) -> dict[str, dict]:
        return {character: await self.capture_guest_generation(bridge, pawn, character)
                for character, pawn in self.guest_capture_targets().items()}

    def guest_lease_ids(self) -> dict[str, str]:
        return {self.guest["character_id"]: self.guest["lease_id"]} if self.guest else {}

    def queue_guest_save(self, character: str, pawn: str, *, game: dict | None = None) -> None:
        game = self.last_game if game is None else game
        for alias, details in game.get("pawns", {}).items():
            if details.get("name") == pawn:
                self.pending_guest_saves[character] = (pawn, _pawn(game, alias))
                return
        raise RuntimeError("The retained guest did not report its character state")

    def remember_resident_guest_states(self) -> None:
        game = self.last_game
        for character, owner in self.native_recipients().items():
            pawn, alias = owner["pawn"], owner["alias"]
            if game.get("pawns", {}).get(alias, {}).get("name") == pawn:
                self.resident_guest_states[character] = (pawn, _pawn(game, alias))
        for character in self.resident_guest_states.keys() - self.guest_lease_ids().keys():
            self.resident_guest_states.pop(character)

    def queue_resident_guest_departure(self, character: str, pawn: str) -> None:
        # Binding pins the exact detached object in C++. A stock pawn can
        # disappear before the worker can issue a live retain command.
        retained = self.resident_guest_states.get(character)
        if retained and retained[0] == pawn and retained[1]["map"] == self.last_game.get("map"):
            self.pending_guest_saves.setdefault(character, retained)

    async def capture_retained_guest_save(self, bridge: Bridge, character: str, source: str) -> dict:
        pawn, state = self.pending_guest_saves[character]
        slot = native_host_save.new_slot()
        snapshot = await bridge.command("native-guest-save-capture-retained", character, slot, timeout=7)
        proof = snapshot.get("native_guest_save_retained_frames", {}).get(character, {})
        health = proof.get("health")
        if (snapshot.get("state") != "hosting" or snapshot.get("map") != source
                or (proof.get("map"), proof.get("pawn"), proof.get("slot")) != (source, pawn, slot)
                or type(health) not in (int, float) or not math.isfinite(health)):
            raise RuntimeError("The game did not verify the retained guest save generation")
        self.last_game, self.last_seen = snapshot, time.monotonic()
        frame = await asyncio.to_thread(native_host_save.record, self.native_profile, slot, source, flush=True)
        return dict(state, health=max(0, health), native_guest_save=dict(frame, character_id=character))

    async def flush_native_world(self, bridge: Bridge) -> None:
        source = self.last_game.get("map")
        snapshot = await bridge.command("native-world-flush", timeout=7)
        proof = snapshot.get("native_world_flush", {})
        if (snapshot.get("state") != "hosting" or snapshot.get("map") != source or proof.get("map") != source
                or proof.get("state") not in ("flushed", "partial", "unavailable", "skipped")):
            raise RuntimeError("The stock world flush did not return an exact current-map report")
        self.last_game, self.last_seen = snapshot, time.monotonic()
        self.control.event("native_world_checkpoint_flushed", **proof)

    async def capture_native_checkpoint(self, bridge: Bridge, slot: str, source: str, pawn: str,
                                        dig_token: str | None, typed_inventory: bool):
        scope = self.last_game.get("save_scope")
        visit = self.zone_epoch
        for attempt in range(2):
            pending = frozenset(self.pending_guest_saves)
            paired = self.last_game.get("native_paired_save_capture") is True
            typed = typed_inventory or bool(pending)
            if typed and not paired:
                raise RuntimeError("The paired typed inventory checkpoint is unavailable")
            guests = ({character: (target, native_host_save.new_slot())
                       for character, target in self.guest_capture_targets().items()} if paired else {})
            arguments = [slot]
            if guests or dig_token:
                arguments.append(dig_token or "-")
                for target, generation in guests.values():
                    arguments.extend((target, generation))
            capture = "native-host-save-capture-typed" if typed else "native-host-save-capture"
            sequence = self.last_game.get("sequence")
            try:
                snapshot = await bridge.command(capture, *arguments, timeout=7)
            except (RuntimeError, TimeoutError) as error:
                detail = str(error)
                reason = detail if re.fullmatch(r"host_save_capture_[a-z_]{1,64}", detail) else type(error).__name__
                if attempt or not paired or detail != "host_save_capture_guest_plan" or type(sequence) is not int:
                    self.control.event("native_checkpoint_command_failed", reason=reason)
                    raise
                # The resident bridge checks the guest roster before writing any
                # generations. Refresh it if stock Quit removed a pawn between
                # sampling the plan and executing the capture.
                fresh = await bridge.wait_for(lambda frame: frame.get("sequence", 0) > sequence, timeout=1)
                if ((fresh.get("state"), fresh.get("map"), fresh.get("save_scope"), self.zone_epoch,
                     fresh.get("pawns", {}).get("local", {}).get("name")) != ("hosting", source, scope, visit, pawn)):
                    raise RuntimeError("The host campaign changed before the checkpoint could be captured") from error
                self.last_game, self.last_seen = fresh, time.monotonic()
            else:
                return snapshot, guests, pending

    async def checkpoint_native(self, bridge: Bridge, proposed_party: dict | None = None, *,
                                unleased_states: dict | None = None,
                                require_guest_frames: frozenset[str] = frozenset(),
                                dig_token: str | None = None, typed_inventory: bool = False,
                                retain_guest_saves: frozenset[str] = frozenset()) -> int:
        # A detached save can already contain XP while its party award is still queued.
        if (rewards := getattr(self, "resident_quest_rewards", None)) and rewards.active:
            raise party.RuleError(native_rewards.UNCONFIRMED)
        if getattr(self, "pending_shop_trade", None) is not None:
            raise party.RuleError(native_finite_shop.PENDING)
        if getattr(self, "pending_board_contract", None) is not None:
            raise party.RuleError(native_board_contract.PENDING)
        if (packages := getattr(self, "resident_sealed_packages", None)) and packages.pending:
            raise party.RuleError(native_sealed_package.REPLY_UNAVAILABLE)
        if (barter := getattr(self, "resident_barter", None)) and barter.pending:
            raise party.RuleError(native_resident_barter.PENDING)
        # The live claim may already have copied the items while its ledger receipt is pending.
        if self.resident_bags.pending:
            raise party.RuleError(native_resident_bags.PENDING)
        if self.resident_placed_pickups.checkpoint_pending:
            # A caller's proposed state was built before the missing ledger receipt.
            if proposed_party is not None:
                raise party.RuleError(native_resident_placed_pickup.PENDING)
            await self.resident_placed_pickups.reconcile(self, bridge)
            if self.resident_placed_pickups.checkpoint_pending:
                raise party.RuleError(native_resident_placed_pickup.PENDING)
        if self.last_game.get(resident_drops.CAPABILITY) and self.resident_drops.pending:
            if proposed_party is not None:
                raise party.RuleError(resident_drops.PENDING)
            await self.resident_drops.reconcile(self, bridge)
            if self.resident_drops.pending:
                raise party.RuleError(resident_drops.PENDING)
        if self.last_game.get("native_buried_birth_pending"):
            raise party.RuleError("host_save_capture_pending_buried_reward")
        if self.native_profile is None:
            if typed_inventory:
                raise RuntimeError("The typed inventory requires a stock campaign checkpoint")
            return await self.commit_checkpoint(proposed_party, unleased_states=unleased_states,
                                                require_guest_frames=require_guest_frames)
        pending_host = self.pending_host_save is not None
        if pending_host:
            typed_inventory = typed_inventory or self.pending_host_save
        source = self.last_game.get("map")
        pawn = self.last_game.get("pawns", {}).get("local", {}).get("name")
        if self.last_game.get("state") != "hosting" or not pawn or source not in self.allowed_maps:
            raise RuntimeError("The canonical native host is unavailable for checkpointing")
        if not dig_token and native_host_dig_live.checkpoint_pending(self):
            raise party.RuleError(native_host_dig_live.WAITING)
        checkpoint_party = self.party if proposed_party is None else proposed_party
        saved_party, escrow_records = await native_loot.flush_pending_escrows(self, bridge, checkpoint_party)
        slot = native_host_save.new_slot()
        snapshot, guests, pending_guests = await self.capture_native_checkpoint(
            bridge, slot, source, pawn, dig_token, typed_inventory,
        )
        require_guest_frames |= pending_guests
        observed = snapshot.get("native_host_save", {})
        expected = {"state": "captured", "slot": slot, "map": source, "pawn": pawn}
        mismatches = [field for field, value in expected.items() if observed.get(field) != value]
        if snapshot.get("map") != source or snapshot.get("state") != "hosting":
            mismatches.append("session")
        if mismatches:
            self.control.event("native_checkpoint_receipt_mismatch", fields=mismatches)
            raise RuntimeError("The game did not verify the exact canonical host save generation")
        for target, generation in guests.values():
            self.verify_guest_capture(snapshot, source, target, generation)

        def flush_generations():
            host_record = native_host_save.record(self.native_profile, slot, source, flush=True)
            guest_records = {character: dict(native_host_save.record(self.native_profile, generation, source, flush=True),
                                             character_id=character)
                             for character, (_, generation) in guests.items()}
            return host_record, guest_records

        record, guest_records = await asyncio.to_thread(flush_generations)
        if "eather_remainder" in observed:
            carry = observed["eather_remainder"]
            if type(carry) not in (int, float) or not 0 <= carry < 1:
                raise RuntimeError("The native host save did not verify its stock Eather carry")
            record["eather_remainder"] = carry
        self.last_game = snapshot
        self.last_seen = time.monotonic()
        if not guests:
            guest_records = await self.capture_guest_records(bridge)
        retained_changes = {}
        if missing := pending_guests.difference(guest_records, unleased_states or {}):
            lease_ids = self.guest_lease_ids()
            for character in sorted(missing):
                saved = await self.capture_retained_guest_save(bridge, character, source)
                guest_records[character] = saved["native_guest_save"]
                retained_changes[character] = (lease_ids.get(character), saved)
        committed_party = saved_party if escrow_records else proposed_party
        cash = snapshot.get("native_wallet")
        if (snapshot.get(NATIVE_RESIDENT_HOST_STATUS) is True
                and type(cash) is int and native_wallet.MIN_CASH <= cash <= native_wallet.MAX_CASH):
            # The stock capture and party metadata must describe the same balance.
            state = self.party if committed_party is None else committed_party
            committed_party = {**state, "economy": {**state["economy"], "wallet": cash, "native_wallet_active": True}}
        revision = await self.commit_checkpoint(committed_party,
                                                native_record=record, guest_records=guest_records,
                                                unleased_states=unleased_states, require_guest_frames=require_guest_frames,
                                                retained_guest_changes=retained_changes)
        if pending_host:
            self.pending_host_save = None
        if escrow_records:
            slots = []
            for (ledger, identity), frame in escrow_records.items():
                # Wipe and scripted travel can commit a copy before updating the live
                # party. Keep the receipt on both copies so arrival cannot flush a
                # source-world escrow after its native object has been released.
                for state in (checkpoint_party, self.party):
                    ledger_rows = state.get(ledger, {})
                    owner = ledger_rows if identity is None else ledger_rows.get(identity, {})
                    escrow = owner.get("escrow") or {}
                    if (escrow.get("pending") is True and escrow.get("slot") == frame["slot"]
                            and escrow.get("map") == frame["map"]):
                        owner["escrow"] = frame
                slots.append(frame["slot"])
            for start in range(0, len(slots), 16):
                try:
                    self.last_game = await bridge.command("native-loot-release-escrows", *slots[start:start + 16])
                    self.last_seen = time.monotonic()
                except (OSError, RuntimeError) as error:
                    self.control.event("native_loot_escrow_release_failed", reason=str(error))
        if pending_guests:
            arguments = []
            holds = getattr(self, "smg_holds", None)
            for character in sorted(pending_guests - retain_guest_saves):
                if holds is not None and (character in holds.strokes or holds.lock.locked()):
                    continue
                self.pending_guest_saves.pop(character)
                frame = guest_records.get(character) or unleased_states[character]["native_guest_save"]
                arguments.extend((character, frame["slot"]))
            for start in range(0, len(arguments), 8):
                try:
                    self.last_game = await bridge.command("native-guest-save-release-retained", *arguments[start:start + 8])
                    self.last_seen = time.monotonic()
                except (OSError, RuntimeError) as error:
                    self.control.event("native_guest_save_retention_release_failed", reason=str(error))
        return revision

    async def end_session(self, bridge: Bridge, transport) -> dict:
        """End this host generation only after its final paired checkpoint."""
        if self.stopping or self.transitioning or self.native_checkpoint_unsafe or self.last_game.get("state") != "hosting":
            raise party.RuleError("native_session_end_unavailable")
        self.transitioning = True
        try:
            if self.smg_holds:
                await self.smg_holds.settle(bridge, stop_all=True)
            required = frozenset()
            if self.persist_native_guest:
                # A confirmed Quit has already committed this guest's exact save.
                # The pawn can vanish before the link finishes retiring.
                committed_leaves = {leave.character for guest_id, leave in self.prepared_guest_leaves.items()
                                    if guest_id in self.confirmed_guest_leaves and leave.epoch == self.zone_epoch}
                required = frozenset(self.roles().values()) - {"host"} - committed_leaves
            revision = await self.checkpoint_native(bridge, require_guest_frames=required)
        finally:
            self.transitioning = False
        self.session_stop_reason = "host_session_ended"
        self.stopping = True
        # A guest can press Continue while the paired checkpoint is pending.
        # The game loop will no longer service those requests, but HostLink
        # waits for their replies before it can return the host to title.
        self.refuse_pending_native_requests()
        peers_acknowledged = 0
        with contextlib.suppress(OSError, RuntimeError):
            peers_acknowledged = await transport.announce_session_end(self.control.generation, revision)
        with contextlib.suppress(OSError):
            self.control.event("host_session_ended", revision=revision, peers_acknowledged=peers_acknowledged)
        return {"revision": revision, "peers_acknowledged": peers_acknowledged}

    def consume_guest_leave(self, guest_id: str) -> bool:
        self.prepared_guest_leaves.pop(guest_id, None)
        if guest_id not in self.confirmed_guest_leaves:
            return False
        self.confirmed_guest_leaves.discard(guest_id)
        return True

    async def guest_leave(self, bridge: Bridge, guest_id: str, character: str, request: dict) -> dict:
        operation, epoch = request["operation_id"], request["target"]
        confirming = request["action"] == link.GUEST_LEAVE_CONFIRM
        prior = self.prepared_guest_leaves.get(guest_id)
        if guest_id in self.confirmed_guest_leaves and prior and (prior.character, prior.operation, prior.epoch) == (character, operation, epoch):
            return {"guest_leave": prior.receipt(self.control.generation)}
        owner = self.native_recipients().get(character, {})
        pawn = owner.get("pawn")
        if (self.stopping or self.transitioning or self.native_checkpoint_unsafe or not self.persist_native_guest
                or self.native_profile is None or self.last_game.get("state") != "hosting" or epoch != self.zone_epoch
                or self.party["wipe"] or not owner.get("connected") or not pawn):
            raise party.RuleError("native_session_leave_unavailable")
        if prior and prior.expires > time.monotonic():
            if (prior.character, prior.pawn, prior.operation, prior.epoch) != (character, pawn, operation, epoch):
                raise party.RuleError("native_session_leave_pending")
            if confirming:
                self.confirmed_guest_leaves.add(guest_id)
                with contextlib.suppress(OSError):
                    self.control.event("guest_leave_confirmed", character_id=character, revision=prior.revision)
            return {"guest_leave": prior.receipt(self.control.generation)}
        if confirming:
            raise party.RuleError("native_session_leave_checkpoint_required")
        self.transitioning = True
        try:
            if self.smg_holds and character in self.smg_holds.strokes:
                raise party.RuleError("native_session_leave_action_pending")
            revision = await self.checkpoint_native(bridge, require_guest_frames=frozenset({character}))
            if not self.authenticated_guest(guest_id) or self.native_recipients().get(character, {}).get("pawn") != pawn:
                raise party.RuleError("native_session_leave_connection_changed")
            prepared = GuestLeave(character, pawn, operation, epoch, revision, time.monotonic() + 12)
            self.prepared_guest_leaves[guest_id] = prepared
        finally:
            self.transitioning = False
        with contextlib.suppress(OSError):
            self.control.event("guest_leave_checkpointed", character_id=character, revision=revision)
        return {"guest_leave": prepared.receipt(self.control.generation)}

    def roles(self) -> dict[str, str]:
        roles = {"host": "host"}
        if self.guest:
            lost = self.guest["disconnected"]
            character = self.guest["character_id"]
            # A temporary loss of the stock pawn does not end the authenticated lease.
            has_entered = self.guest.get("entered") or self.guest_pawn or self.awaiting_zone_guest == character
            if (lost is None or time.monotonic() - lost < DEFAULT_RECONNECT_GRACE) and has_entered:
                roles["guest"] = character
        return roles

    def role_pawn(self, role: str) -> tuple[str, object | None]:
        if role == "host":
            return "local", None
        if self.native_guest:
            observed = self.last_game.get("pawns", {}).get("guest", {}).get("name")
            if not self.guest_pawn or observed != self.guest_pawn:
                return "", None
        return "guest", None

    def restart_admission_refusal(self, request, *, capacity):
        guard = getattr(self, "restart_wipe_guard", None)
        if guard and guard.waiting:
            area = self.last_game.get("map") if self.last_game.get("state") == "hosting" else None
            return guard.admission_refusal(
                {"map": area, "party": self.party}, self.native_recipients(),
                self.store.status()["leases"], capacity, request["guest_id"], request["character_id"],
            )
        return None

    def wipe_roster(self, roles):
        guard = getattr(self, "restart_wipe_guard", None)
        if guard and guard.waiting:
            area = self.last_game.get("map") if self.last_game.get("state") == "hosting" else None
            return guard.wipe_roster({"map": area, "party": self.party}, roles, self.native_recipients())
        return tuple(roles.values())

    def native_recipients(self) -> dict[str, dict]:
        if not self.native_guest or not self.guest or not self.guest_pawn:
            return {}
        scope = self.last_game.get("native_guest_save", {})
        if scope.get("state") != "bound" or scope.get("pawn") != self.guest_pawn:
            return {}
        return {self.guest["character_id"]: {"role": "guest", "alias": "guest", "pawn": self.guest_pawn,
                                             "connected": self.guest["disconnected"] is None}}

    def native_world_state(self) -> dict:
        return {key: self.last_game[key] for key in ("native_scene", "native_rules", "native_reputation", "native_seed",
                                                    native_mindcore.SCENE, native_resident_scientist.KEY)
                if key in self.last_game}

    def sync_native_health_limits(self) -> None:
        self.native_health_readback = None
        if (not self.native_guest or not self.native_zones or self.native_profile is None
                or self.last_game.get("state") != "hosting"):
            return
        pawns = self.last_game.get("pawns", {})
        exact = {"host": pawns.get("local", {})}
        for character, owner in self.native_recipients().items():
            pawn = pawns.get(owner["alias"], {})
            if pawn.get("name") == owner["pawn"]:
                exact[character] = pawn
        readback = {}
        for character, pawn in exact.items():
            maximum = pawn.get("max_health")
            player = self.party["players"].get(character)
            if not player or type(maximum) not in (int, float) or not math.isfinite(maximum) or maximum < 1:
                continue
            if maximum != player["max_health"]:
                if not player["downed"]:
                    player["health"] = maximum if player["health"] == player["max_health"] else min(player["health"], maximum)
                player["max_health"] = maximum
            health = pawn.get("health")
            if type(health) in (int, float) and math.isfinite(health) and 0 < health <= maximum:
                readback[character] = health
        self.native_health_readback = self.zone_epoch, self.last_game.get("map"), readback

    def _public_roster(self):
        return None, self.native_recipients()

    def public_gameplay(self, *, viewer: str | None = None, roster=None) -> dict:
        names, recipients = self._public_roster() if roster is None else roster
        view = party.public_state(self.party, self.roles(), test_fixtures=self.fixtures)
        if (self.native_health_readback and not self.transitioning and self.last_game.get("state") == "hosting"
                and self.native_health_readback[:2] == (self.zone_epoch, self.last_game.get("map"))):
            health = self.native_health_readback[2]
            for player in view["players"].values():
                if not player["downed"] and player["character_id"] in health:
                    player["health"] = health[player["character_id"]]
        view["host_world"] = self.native_world_state()
        if cue_frame := self.pickup_audio.frame(self.last_game, self.zone_epoch):
            view[native_pickup_audio.KEY] = cue_frame
        if (outfits := native_player_avatar.frame(self, recipients=recipients)) is not None:
            view[native_player_avatar.KEY] = outfits
        if type(self.last_game.get(native_stash.SETTING)) is bool:
            view[native_stash.SETTING] = self.last_game[native_stash.SETTING]
            view[native_stash.SITES] = self.last_game.get(native_stash.SITES, {})
            if self.last_game.get(native_stash.CENSUS_SNAPSHOT) is True:
                view[native_stash.CENSUS_SNAPSHOT] = True
        if native_mindcore._ready(self.last_game, 2) and native_mosby_tape.instructions_download_unlocked(self.party):
            view["host_world"][native_mosby_station_view.DOWNLOAD_READY] = True
        carry = getattr(self, "mindcore_carry", None)
        if carry and (frame := carry.public()) is not None:
            view[native_mindcore_carry.PUBLIC] = frame
        balance = self.last_game.get("native_wallet")
        if self.native_zones and type(balance) is int:
            view["shared_wallet"] = balance
        debt = self.last_game.get(native_wallet.DEBT_STATUS)
        if self.native_zones and type(debt) is int:
            view[native_wallet.DEBT] = debt
            if self.last_game.get(native_wallet.ESCAPE_STATUS) is True and not self.transitioning:
                view[native_wallet.ESCAPE] = self.zone_epoch
        merchant_revisions = self.last_game.get(native_finite_shop.STOCK_REVISION)
        if merchant_revisions and not self.transitioning:
            view[native_finite_shop.STOCK_REVISION] = {
                "map": self.last_game.get("map"), "epoch": self.zone_epoch, "revisions": merchant_revisions,
            }
        view["native_backpacks"] = native_inventory_death.visible_bags(self.party, viewer)
        drop_capable = self.last_game.get(native_guest_drop_record.CAPABILITY) == 1
        if drop_capable:
            view[native_guest_drop_record.CAPABILITY] = 1
            if self.last_game.get(native_guest_drop_record.GENERIC_CAPABILITY) == 1:
                view[native_guest_drop_record.GENERIC_CAPABILITY] = 1
        if viewer is not None and self.resident_native_host:
            view[native_guest_drop_record.STATE] = self.resident_drops.view(self, viewer)
        elif drop_capable:
            view[native_guest_drop_record.STATE] = native_guest_drop.visible_drops(self.party, self.last_game.get("map"))
        view[native_authored_pickup.STATE_KEY] = self.party.get(native_authored_pickup.STATE_KEY, {})
        if self.last_game.get("map") == native_authored_pickup.SCAV_BAR:
            view[native_authored_pickup.GOLD_BAG_VIEW] = (
                native_authored_pickup.GOLD_BAG not in view[native_authored_pickup.STATE_KEY]
                and native_authored_pickup._displayed(self.last_game, native_authored_pickup.GOLD_BAG).get("state") == "available")
        if self.last_game.get(native_loose_pickup.CAPABILITY) == 1:
            hidden = view[native_loose_pickup.STATE] = self.loose_pickups.hidden(self)
            if not self.resident_native_host and (placements := native_loose_pickup.quest_frame(self, hidden)) is not None:
                view[native_loose_pickup.QUEST_FRAME] = placements
        if self.resident_native_host and (placements := self.resident_placed_pickups.quest_frame(self)) is not None:
            view[native_loose_pickup.QUEST_FRAME] = placements
        if mushrooms := native_mushrooms.frame(self.last_game, self.zone_epoch):
            view[native_mushrooms.KEY] = mushrooms
        if package := native_host_dig_live.package_frame(self):
            view[native_host_dig_live.PACKAGE_FRAME] = package
        if dead_drop := native_dead_drop.frame(self):
            view[native_dead_drop.FRAME] = dead_drop
        if cabinet := native_dust_cabinet.frame(self):
            view[native_dust_cabinet.frame_key(cabinet["map"])] = cabinet
        if locker := native_savlo_locker.frame(self):
            view[native_savlo_locker.FRAME] = locker
        world_view = self.last_game.get("native_world_view")
        area = self.last_game.get("map")
        if (world_view and world_view.get("mode") == "sample" and world_view.get("map") == area
                and native_weather_view.valid_day_actor(area, world_view.get("actor"))):
            view["host_world"]["native_world_view"] = world_view
            if sirens := native_weather_view.siren_frame(self.last_game, area):
                view["host_world"][native_weather_view.KEY] = sirens
            if time.monotonic() - self.last_seen < 2 and (ambience := self.last_game.get(native_storm_ambience.KEY)):
                view["host_world"][native_storm_ambience.KEY] = {**ambience, "map": area, "epoch": self.zone_epoch}
            if strikes := native_weather_view.lightning_frame(self.last_game, area, time.monotonic() - self.last_seen):
                view["host_world"][native_weather_view.LIGHTNING] = strikes
        view["native_quests"] = self.party.get("native_quests", {})
        if self.resident_native_host and not self.transitioning and (
                journal := self.stock_quest_journal.frame(area, self.zone_epoch)) is not None:
            view["host_world"][native_stock_quest_journal.KEY] = journal
        if jammer_pose := native_flood_jammer.pose_frame(self.last_game, self.zone_epoch):
            view[native_flood_jammer.POSE] = jammer_pose
        if (self.resident_native_host and not self.transitioning and area in native_flood_jammer.OBJECTIVES
                and time.monotonic() - self.last_seen < 2
                and (jammer := self.last_game.get(native_flood_jammer.RESIDENT_STATE))):
            view[native_flood_jammer.RESIDENT_STATE] = {"map": area, "epoch": self.zone_epoch, "state": jammer}
        if rolls := native_loot.published_for_host(self, area):
            view[native_loot.STATE_KEY] = rolls
        if locks := self.last_game.get(native_loot.VEHICLE_LOCKS):
            view[native_loot.VEHICLE_LOCKS] = locks
        if self.resident_native_host and (unlocked := self.last_game.get(native_loot.CRATE_UNLOCKS)):
            view[native_loot.CRATE_UNLOCKS] = {"visit": self.zone_epoch, "actors": unlocked}
        if alarms := self.last_game.get(native_loot.STOCK_ALARMS):
            view[native_loot.STOCK_ALARMS] = alarms
        if boxes := self.last_game.get(native_loot.POWER_BOX_STATES):
            view[native_loot.POWER_BOX_STATES] = boxes
        if flashlight := native_flashlight.frame(self):
            view[native_flashlight.KEY] = flashlight
        if doors := self.stock_doors.world_frame(self.last_game, self.zone_epoch):
            view[native_stock_door.KEY] = doors
        switches = (self.stock_power.frame(self.last_game, self.zone_epoch) if self.resident_native_host
                    else native_stock_switch.world_frame(self.last_game, self.zone_epoch))
        if switches:
            view[native_stock_switch.KEY] = switches
        if rolls := self.party.get(native_enemy_loot.STATE_KEY):
            view[native_enemy_loot.STATE_KEY] = native_enemy_loot.published(rolls)
            if frame := native_enemy_loot.shell_frame(self):
                view[native_enemy_shells.FRAME_KEY] = frame
        if drops := self.stock_drop_publication.frame(self.party, self.last_game, pinned=self.world_loot.moving):
            view[native_stock_enemy_drops.STATE] = drops
        if moving := self.world_loot.moving_ids(area, self.zone_epoch):
            view[native_world_loot.MOVING] = sorted(moving)
        if broker_cue := native_stock_enemy_drops.broker_cue_frame(self.last_game, self.zone_epoch):
            view[native_stock_enemy_drops.BROKER_CUE] = broker_cue
        if pending := pending_cube(self.party):
            cube, itinerary = pending
            view["pending_item_travel"] = {"item": cube, "source": itinerary["source"],
                                           "destination": itinerary["destination"]}
        if matrix := native_matrix.pending(self.party):
            view["pending_item_travel"] = {"item": "matrix", **{key: matrix[key] for key in ("source", "destination", "phase")}}
        if dream := native_dream.visit(self.party):
            view["stardust_visit"] = {key: dream[key] for key in ("phase", "destination", "return_map", "deadline")}
            view["stardust_visit"]["return_blockers"] = self.dream_blockers
        if self.native_guest:
            view["native_inventory_projected"] = self.native_pickup.projected()
        if view["wipe"] and self.party["wipe"].get("native") and not self.party["wipe"].get("native_committed"):
            view["wipe"].update(native_inventory_ready=True, deadline=None, remaining_seconds=None)
        if names is not None:
            view["native_pawns"] = names
        return view

    def act(self, actor: str, operation_id: str, action: str, target: str | None,
            amount: int | None = None, retained: dict | None = None, *,
            last_native_target: dict | None = None) -> dict:
        if self.native_checkpoint_unsafe:
            raise party.RuleError("native_transaction_busy")
        if self.stopping or self.transitioning or time.monotonic() - self.last_seen > POSITION_MAX_AGE:
            raise party.RuleError("game_snapshot_unavailable")
        roles = self.roles()
        pawns = self.authoritative_pawns(roles)
        if action == "native-down" and target is not None and last_native_target:
            pawns.setdefault(target, last_native_target)
        if action == "test-damage":
            if actor != "host" or not self.fixtures:
                raise party.RuleError("action_unavailable")
            if target is not None and isinstance(target, str):
                target = roles.get(target, target)
        eligible = self.wipe_roster(roles) if action in ("native-down", "test-damage") else tuple(roles.values())
        candidate, result = party.transition(
            self.party, actor, operation_id, action, target, pawns,
            loot_available=self.fixtures and self.marker_ready, test_fixtures=self.fixtures,
            test_damage=amount, eligible=eligible, retained=retained, now=time.time(),
        )
        if candidate is not self.party:
            revision = self.checkpoint(candidate)
            self.party = candidate
            with contextlib.suppress(OSError):
                self.control.event("gameplay_action", character_id=actor, operation_id=operation_id,
                                   revision=revision, **result)
        return result

    def authoritative_pawns(self, roles: dict[str, str]) -> dict:
        pawns = {}
        if time.monotonic() - self.last_seen > POSITION_MAX_AGE:
            return pawns
        for role, character_id in roles.items():
            alias, _ = self.role_pawn(role)
            details = _pawn(self.last_game, alias)
            if details and all(axis is not None for axis in details["location"]):
                pawns[character_id] = details
        return pawns

    def item_travel_pending(self) -> bool:
        return bool(pending_cube(self.party) or native_dream.visit(self.party) or native_matrix.pending(self.party))

    def travelling_guests(self) -> dict[str, dict]:
        guest = _pawn(self.last_game, "guest")
        return {"guest": guest} if guest else {}

    def begin_zone_guests(self, transport) -> None:
        if self.enrollment:
            self.enrollment.begin_travel()

    async def reopen_zone_guests(self, transport, roles: dict[str, str], prior: dict[str, dict], *,
                                 committed: dict[str, dict] | None = None) -> None:
        guest = self.guest
        character = roles.get("guest")
        if committed is not None and character:
            if character not in committed or self.saved_native_guest() != committed[character]:
                raise RuntimeError("The returning guest no longer owns its committed source generation")
        if transport is not None:
            await transport.refresh_game_routes()
        if self.enrollment and character and guest:
            if self.guest is not guest or guest["character_id"] != character:
                raise RuntimeError("The authenticated guest changed during destination enrollment")
            reservation = self.enrollment.reserve(guest["guest_id"], character, self.last_game)
            if reservation.state != "reserved":
                raise RuntimeError(f"The destination could not reserve the native guest ({reservation.reason})")
        self.awaiting_zone_guest = roles.get("guest")
        self.guest_pawn = None
        if self.guest:
            self.guest["restore"] = ({"health": prior.get("guest", {}).get("health")}
                                     if self.native_guest and committed is None else {})
            frame = committed.get(character) if committed is not None else self.saved_native_guest()
            if frame:
                self.guest["restore"]["native_guest_save"] = frame

    def travel_refusal(self, destination: str, roles: dict[str, str], *, respawning: bool = False,
                       staying: bool = False, exit_crossing: int | None = None) -> dict | None:
        if self.resident_bags.pending:
            return {"ok": False, "error": native_resident_bags.PENDING}
        if native_kill_volume.pending(self.last_game):
            return {"ok": False, "error": native_kill_volume.PENDING}
        if native_host_dig_live.checkpoint_pending(self):
            return {"ok": False, "error": native_host_dig_live.WAITING}
        if self.party["wipe"] and not respawning:
            return {"ok": False, "error": "wipe_in_progress"}
        if not respawning and any(actor in self.party["pending_spawns"] for actor in roles.values()):
            return {"ok": False, "error": "respawn_in_progress"}
        current = self.last_game.get("map", "")
        gate = travel_decision("host", current, destination, ("host",) if respawning else tuple(roles.values()),
                               self.authoritative_pawns(roles), allowed_maps=self.allowed_maps, allow_same_zone=staying)
        # A stock crossing is rechecked against its original regroup point in the game thread.
        blockers = [blocker for blocker in gate["blockers"] if exit_crossing is None or blocker["reason"] != "too_far"]
        if blockers:
            return {"ok": False, "error": "travel_blocked", "blockers": blockers}
        return None

    def travel_party_proof(self, roles: dict[str, str]) -> tuple[str, tuple[str, ...], tuple[str, ...]]:
        census = _census(self.last_game)
        connections = {(row.controller, row.pawn): (identifier, row) for identifier, row in census.connections.items()
                       if row.state == "ready"}
        if len(census.connections) != len(roles) - 1 or len(connections) != len(census.connections):
            raise ValueError("native_roster_unavailable")
        exact_guests, characters = [], []
        for role, character_id in roles.items():
            if role == "host":
                continue
            alias, binding = self.role_pawn(role)
            pawn = self.last_game["pawns"][alias]
            identifier, row = connections.pop((pawn["controller"], pawn["name"]))
            if binding and (identifier != binding.connection_id or row.name != binding.connection):
                raise ValueError("native_roster_unavailable")
            exact_guests.extend((identifier, row.name, row.controller, row.pawn))
            characters.append(character_id)
        return census.driver, tuple(exact_guests), tuple(characters)

    def committed_travel_departure(self, revision: int, source: str,
                                   characters: tuple[str, ...]) -> tuple[str, dict[str, dict]]:
        status = self.store.status()
        world = status["world"]
        host = world.get("native_host_save", {})
        host_slot = host.get("slot")
        if (status["revision"] != revision or world.get("map") != source or host.get("map") != source
                or not isinstance(host_slot, str) or not native_host_save.SLOT.fullmatch(host_slot)):
            raise RuntimeError("The source host checkpoint does not match the native departure")
        saves = {row["character_id"]: row["state"].get("native_guest_save") for row in status["characters"]}
        guests = {}
        for character in characters:
            frame = saves.get(character)
            slot = frame.get("slot") if isinstance(frame, dict) else None
            if (not isinstance(slot, str) or not native_host_save.SLOT.fullmatch(slot)
                    or frame.get("map") != source or frame.get("character_id") != character):
                raise RuntimeError("The source guest checkpoint does not match the native departure")
            guests[character] = frame
        return host_slot, guests

    async def travel(self, bridge: Bridge, transport, destination: str, *, respawning: bool = False,
                     entrance: str | None = None) -> dict:
        if not respawning and self.item_travel_pending():
            return {"ok": False, "error": "item_travel_pending"}
        roles = self.roles()
        if refusal := self.travel_refusal(destination, roles, respawning=respawning):
            return refusal
        current = self.last_game["map"]
        if not respawning and (current not in PLAYTEST_MAPS or entrance is not None):
            expected = AUTHORED_EXITS.get((current, destination))
            if not expected or entrance != expected:
                return {"ok": False, "error": "authored_exit_required"}
        self.transitioning = True
        try:
            return await self.switch_zone(bridge, transport, destination, entrance, roles,
                                          recheck_party=not respawning)
        finally:
            self.transitioning = False

    async def switch_zone(self, bridge: Bridge, transport, destination: str, entrance: str | None,
                          roles: dict[str, str], *, gold_guid: str | None = None, blue_plan: dict | None = None,
                          dream_plan: dict | None = None, random_plan: tuple[str, dict] | None = None,
                          matrix_plan: dict | None = None, authored_plan: AuthoredRoute | None = None,
                          respawn_plan: dict | None = None, source_flushed: bool = False,
                          recheck_party: bool = False, exit_crossing: int | None = None,
                          wipe_travel: native_resident_wipe.WipeTravel | None = None) -> dict:
        resident_travel = self.resident_native_host
        scripted = (resident_transport.committed_route(
            self.party, self.last_game.get("map"), destination, entrance, gold_guid=gold_guid, blue_plan=blue_plan,
            random_plan=random_plan)
            if resident_travel and (gold_guid or blue_plan or random_plan) else None)
        if scripted:
            if scripted.stays_in_world:
                return await self.place_resident_scripted_party(bridge, roles, scripted)
            recheck_party = True
        resident_dream = resident_travel and dream_plan is not None
        if resident_dream:
            if dream_plan != native_dream.visit(self.party):
                return {"ok": False, "error": "native_dream_visit_changed"}
            recheck_party = True
        resident_matrix = resident_travel and matrix_plan is not None
        if resident_matrix:
            if (matrix_plan != native_matrix.pending(self.party) or matrix_plan["phase"] != "debited"
                    or matrix_plan["source"] != self.last_game.get("map") or matrix_plan["destination"] != destination):
                return {"ok": False, "error": "matrix_travel_visit_changed"}
            recheck_party = True
        if wipe_travel and (not resident_travel or wipe_travel is not self.resident_wipe.travel
                            or not self.resident_wipe.draft or destination != wipe_travel.route.destination
                            or not set(roles.values()) <= wipe_travel.vitals.keys() or not recheck_party):
            return {"ok": False, "error": "native_wipe_travel_unavailable"}
        if resident_travel and not (wipe_travel or scripted or resident_dream or resident_matrix) and (authored_plan is None
                                                   or exit_crossing is None or not recheck_party):
            return {"ok": False, "error": "exit_crossing_unavailable"}
        if (resident_travel and authored_plan and authored_plan.kind == "door"
                and not authored_plan.discovered and authored_plan not in AUTHORED_ROUTES):
            return {"ok": False, "error": "authored_door_destination_unverified"}
        if self.resident_bags.pending:
            return {"ok": False, "error": native_resident_bags.PENDING}
        # Stardust departure settles the trigger before opening its debit and travel transaction.
        if (holds := getattr(self, "smg_holds", None)) and not (dream_plan and dream_plan["phase"] == "departing"):
            await holds.settle(bridge, stop_all=True)
        source_frame = self.last_game
        current = source_frame["map"]
        guests = self.travelling_guests()
        departure_proof = None
        self.control.event("zone_travel_requested", source=current, destination=destination)
        if resident_travel:
            required = frozenset(roles.values()) - {"host"}
            if not wipe_travel:
                source_revision = await self.checkpoint_native(bridge, require_guest_frames=required)
            elif wipe_travel.source_revision is not None:
                source_revision = wipe_travel.source_revision
                if self.store.revision != source_revision:
                    wipe_travel.invalidate_checkpoint()
                    return {"ok": False, "error": "wipe_recovery_checkpoint_changed"}
            else:
                source_party = self.resident_wipe.checkpoint_party(self, wipe_travel)
                required = frozenset(wipe_travel.vitals) - {"host"}
                source_revision = await self.checkpoint_native(bridge, source_party, require_guest_frames=required,
                                                               retain_guest_saves=required)
                wipe_travel.source_revision = source_revision
        elif self.world_flush_supported and not source_flushed:
            await self.flush_native_world(bridge)
            await self.checkpoint_native(bridge)
        elif (self.native_profile is not None or self.native_guest and any(
            guest.get("health") is not None for guest in guests.values()
        )) and not (
            gold_guid or blue_plan or dream_plan or random_plan or matrix_plan
        ):
            await self.checkpoint_native(bridge)
        if recheck_party:
            # Capturing the source save does not freeze the listen server's pawns.
            saved_sequence = self.last_game["sequence"]
            try:
                snapshot = await bridge.wait_for(lambda game: game["sequence"] > saved_sequence,
                                                 timeout=POSITION_MAX_AGE)
            except TimeoutError:
                return {"ok": False, "error": "game_snapshot_unavailable"}
            if resident_travel:
                self._raise_if_returned_to_title(snapshot)
            self.last_game, self.last_seen = snapshot, time.monotonic()
            expected_host = source_frame.get("pawns", {}).get("local", {})
            observed_host = snapshot.get("pawns", {}).get("local", {})
            expected_roster = source_frame.get("native_roster", {})
            observed_roster = snapshot.get("native_roster", {})
            if (snapshot.get("map") != current or snapshot.get("state") != "hosting"
                    or snapshot.get("mode") != "host" or snapshot.get("server_connection") is not False
                    or not expected_host.get("name") or not expected_host.get("controller")
                    or observed_host.get("name") != expected_host["name"]
                    or observed_host.get("controller") != expected_host["controller"]
                    or (expected_roster.get("state") == "qualified"
                        and (observed_roster.get("state"), observed_roster.get("driver"))
                        != ("qualified", expected_roster.get("driver")))):
                return {"ok": False, "error": "travel_source_changed"}
            if wipe_travel and (snapshot.get("save_scope"), snapshot.get(native_resident_party.VISIT_ROW)) != (
                    self.resident_wipe.draft.visit[1:]):
                return {"ok": False, "error": "native_wipe_travel_source_changed"}
            live_roles = self.roles()
            if (exit_crossing is not None or wipe_travel or scripted or resident_dream or resident_matrix) and live_roles != roles:
                return {"ok": False, "error": "travel_source_changed"}
            roles = live_roles
            regroup_crossing = None if authored_plan and authored_plan.kind == "door" else exit_crossing
            if refusal := self.travel_refusal(destination, roles, respawning=bool(wipe_travel), exit_crossing=regroup_crossing):
                return refusal
            guests = self.travelling_guests()
            if (resident_dream or resident_matrix or source_frame.get("native_zone_party_guard")
                    or snapshot.get("native_zone_party_guard")):
                try:
                    driver, exact_guests, characters = self.travel_party_proof(roles)
                except (KeyError, ValueError):
                    return {"ok": False, "error": "native_roster_unavailable"}
                step = str(authored_plan.travel_time_step or 0) if authored_plan else "-"
                if exit_crossing is not None:
                    step = f"{step}:{exit_crossing}"
                departure_proof = (current, step, driver, observed_host["name"], observed_host["controller"], *exact_guests)
            if (exit_crossing is not None or wipe_travel or scripted or resident_dream or resident_matrix) and not departure_proof:
                return {"ok": False, "error": "exit_crossing_unavailable"}
        recovery_pending = bool(gold_guid or blue_plan or dream_plan or random_plan or matrix_plan or respawn_plan)
        stock_loading = (not resident_travel and departure_proof is not None and (authored_plan is not None or entrance is not None)
                         and source_frame.get("native_zone_loading_support") is True and not recovery_pending)
        resident_guest_loading = resident_travel and authored_plan is not None and not recovery_pending
        if resident_travel:
            if not departure_proof or not self.native_profile:
                return {"ok": False, "error": "native_roster_unavailable"}
            try:
                checkpoint_owners = (tuple(owner for owner in wipe_travel.vitals if owner != "host")
                                     if wipe_travel else characters)
                host_slot, committed_guests = self.committed_travel_departure(source_revision, current, checkpoint_owners)
            except RuntimeError:
                if not wipe_travel:
                    raise
                wipe_travel.invalidate_checkpoint()
                return {"ok": False, "error": "wipe_recovery_checkpoint_changed"}
            source_guest_pawns = dict(zip(characters, exact_guests[3::4], strict=True))
            if wipe_travel:
                wipe_travel.generations = committed_guests
                source_guest_pawns = {owner: binding.pawn for owner, binding in self.resident_wipe.draft.members.items()
                                      if owner != "host"}

        def defer_departure(reason: str) -> dict:
            if scripted or resident_dream or resident_matrix:
                return {"ok": False, "error": reason, "pending": True}
            # Item travel and party respawns can already have a committed source checkpoint.
            if recovery_pending:
                raise RuntimeError(reason)
            return {"ok": False, "error": reason}

        stage = "loading_cue"
        try:
            if stock_loading or resident_guest_loading:
                self.loading_zone = destination
            if stock_loading:
                await _start_zone_loading(bridge, self.control, destination, "host")
                # Paint the stock fade while the game routes remain open. The
                # native departure command still checks the live party after it.
                await asyncio.sleep(STOCK_ZONE_FADE_SECONDS)
            authorization = ("blue", blue_plan["guid"]) if blue_plan else (gold_guid,) if gold_guid else ()
            if random_plan:
                cube, itinerary = random_plan
                authorization = (cube, itinerary["guid"])
                if not scripted:
                    native_zone_lease.renew(bridge)
            returning = dream_plan and dream_plan["phase"] == "returning"
            if dream_plan:
                authorization = ("stardust-return",) if returning else (dream_plan["kind"], dream_plan["guid"])
                if not resident_dream:
                    native_zone_lease.renew(bridge)
            if matrix_plan:
                authorization = ("matrix", matrix_plan["guid"])
                if not resident_matrix:
                    native_zone_lease.renew(bridge)
            if authored_plan:
                authorization = ("authored", str(authored_plan.travel_time_step or 0))
            cqc_profile = native_enemy_loot.BY_MAP.get(current) if getattr(self, "native_dead_bridge_enemy_loot", False) else None
            pending_capacity = len(cqc_profile.actors) if cqc_profile and not resident_travel else 0
            stage = "departure"
            if resident_travel:
                if wipe_travel:
                    command = native_resident_wipe.TRAVEL
                    absent = ",".join(sorted(committed_guests.keys() - set(characters))) or "-"
                    departure_args = [self.native_profile.id, current, destination, self.resident_wipe.draft.identifier,
                                      host_slot, absent]
                elif scripted:
                    command = resident_transport.TRAVEL
                    departure_args = scripted.arguments(self.native_profile.id, host_slot)
                elif resident_dream:
                    command = native_resident_dream.TRAVEL
                    departure_args = native_resident_dream.travel_arguments(
                        self.native_profile.id, current, destination, host_slot, dream_plan)
                elif resident_matrix:
                    command = native_matrix.STOCK_TRAVEL
                    departure_args = [self.native_profile.id, current, destination, matrix_plan["guid"],
                                      matrix_plan["id"], host_slot]
                else:
                    command = "native-resident-host-travel"
                    step = "-" if authored_plan.travel_time_step is None else str(authored_plan.travel_time_step)
                    departure_args = [self.native_profile.id, current, destination, entrance, str(exit_crossing),
                                      step, host_slot]
                for character, saved in committed_guests.items():
                    departure_args.extend((character, saved["slot"]))
            else:
                command, arguments = ("travel-party", departure_proof) if departure_proof else ("travel", authorization)
                departure_args = [destination, *arguments]
            departure_sequence = self.last_game["sequence"] if resident_travel else None
            departure_id = uuid.uuid4().hex if resident_travel else None
            departure_reply_lost = False
            expected = "stock wipe recovery travel requested" if wipe_travel else "zone travel requested"
            if resident_dream:
                expected = "stock dream return requested" if returning else "stock dream travel requested"
            elif resident_matrix:
                expected = "stock Matrix travel requested"
            for attempt in range(pending_capacity + 1):
                hold = transport.hold_game_routes() if transport else contextlib.nullcontext()
                with hold:
                    try:
                        options = {"command_id": departure_id} if resident_travel else {}
                        departure = await bridge.command(command, *departure_args, **options)
                    except LocalCommandNotSubmitted as error:
                        if resident_travel:
                            return defer_departure(str(error))
                        raise
                    except (OSError, RuntimeError, ValueError) as error:
                        if resident_travel and isinstance(error, (LocalCommandReplyUnavailable, TimeoutError)):
                            # OpenLevel may already be running. Use the native arrival
                            # observation to settle this departure without replaying it.
                            departure_reply_lost = True
                            self.control.event("zone_travel_departure_reply_lost", source=current,
                                               destination=destination, reason=str(error)[:256])
                            break
                        if wipe_travel and str(error) == "wipe_recovery_checkpoint_changed":
                            wipe_travel.invalidate_checkpoint()
                        if resident_travel and (str(error) in {"travel_source_changed", "exit_crossing_unavailable",
                                                               "authored_door_destination_unverified"}
                                                or wipe_travel and str(error).startswith(("native_wipe_", "party_recovery_",
                                                                                        "wipe_recovery_"))
                                                or (scripted or resident_dream) and str(error).startswith("scripted_travel_")
                                                or resident_matrix and str(error).startswith("matrix_travel_")):
                            return defer_departure(str(error))
                        self.begin_zone_guests(transport)
                        raise
                    message = departure.get("ack", {}).get("message")
                    if message in ("travel_source_changed", "native_roster_unavailable", "game_snapshot_unavailable",
                                   "exit_crossing_unavailable", native_kill_volume.PENDING,
                                   "stock_live_dig_checkpoint_pending"):
                        return defer_departure(message)
                    if departure_proof:
                        moving = {f"travel_blocked:{index}": character for index, character in enumerate(characters, 1)}
                        if message in moving:
                            return {"ok": False, "error": "travel_blocked",
                                    "blockers": [{"id": moving[message], "reason": "too_far"}]}
                    if message != native_enemy_loot.PENDING:
                        if message != expected:
                            raise RuntimeError("The game did not verify the checked party departure")
                        if resident_travel:
                            departure_sequence = departure["sequence"]
                        else:
                            self.begin_zone_guests(transport)
                        break
                if attempt == pending_capacity:
                    return defer_departure(native_enemy_loot.PENDING)
                pending_frame = departure
                if departure.get("map") != current:
                    try:
                        pending_frame = await bridge.wait_for(
                            lambda game: game["sequence"] > departure["sequence"] and game.get("map") == current
                            and game.get("state") == "hosting", timeout=POSITION_MAX_AGE)
                    except TimeoutError:
                        return defer_departure(native_enemy_loot.PENDING)
                self.last_game, self.last_seen = pending_frame, time.monotonic()
                if not native_enemy_loot.pending(self) or await native_enemy_loot.observe(self, bridge):
                    return defer_departure(native_enemy_loot.PENDING)
            stage = "destination_listener"
            departure_accepted = not departure_reply_lost
            restored_reason = "stock_zone_travel_restored_source"

            def travel_settled(game):
                nonlocal departure_accepted
                if resident_travel:
                    if game["sequence"] <= departure_sequence:
                        return False
                    self._raise_if_returned_to_title(game)
                    if game.get(NATIVE_RESIDENT_HOST_STATUS) is not True or game.get("save_scope") != self.native_profile.id:
                        return False
                    ack = game.get("ack", {})
                    if (ack.get("id"), ack.get("result"), ack.get("message")) == (departure_id, "accepted", expected):
                        departure_accepted = True
                    if game.get("map") == current and departure_accepted and game.get("diagnostic") == restored_reason:
                        try:
                            census = _census(game)
                        except ValueError:
                            return False
                        local = game.get("pawns", {}).get("local", {})
                        return (census.driver, local.get("name"), local.get("controller")) == departure_proof[2:5]
                if game.get("state") != "hosting" or game.get("map") != destination:
                    return False
                if not departure_reply_lost:
                    return True
                # The new listener and native arrival must agree before the
                # normal route-specific arrival checks and checkpoint run.
                if game.get("native_authored_arrival", {}).get("destination") != destination:
                    return False
                try:
                    census = _census(game)
                except ValueError:
                    return False
                return census.driver != departure_proof[2] and not census.connections

            # Keep the source admissions while stock travel is unresolved. Hold
            # game traffic until the original listener returns or the new one is ready.
            hold = transport.hold_game_routes() if resident_travel and transport else contextlib.nullcontext()
            with hold:
                observed = await bridge.wait_for(travel_settled, timeout=22)
                if resident_travel and observed["map"] == destination:
                    self.begin_zone_guests(transport)
            await asyncio.to_thread(verify_loopback_socket, bridge.process.pid, self.internal_port)
            if resident_travel and observed["map"] == current:
                self.last_game, self.last_seen = observed, time.monotonic()
                if wipe_travel:
                    wipe_travel.invalidate_checkpoint()
                self.control.event("zone_travel_restored_source", source=current, destination=destination)
                return defer_departure(restored_reason)
            stage = "arrival"
            if wipe_travel:
                self.resident_wipe.confirm_arrival(observed, wipe_travel)
            elif scripted:
                scripted.verify_arrival(observed)
            elif resident_dream:
                if not returning:
                    observed = await bridge.wait_for(partial(self.dream_isolated, destination=destination), timeout=7)
                native_resident_dream.verify_arrival(observed, dream_plan)
            elif authored_plan:
                observed = (self.verify_authored_arrival(observed, authored_plan) if resident_travel
                            else await self.authored_arrival(bridge, authored_plan))
            elif matrix_plan:
                guid = matrix_plan["guid"]
                anchor = native_matrix.anchor(self.party, guid)
                if resident_matrix:
                    native_matrix.verify_stock_arrival(observed, matrix_plan, anchor)
                else:
                    observed = await matrix_service.place(bridge, observed, guid, anchor)
            elif dream_plan and not returning:
                await bridge.wait_for(partial(self.dream_isolated, destination=destination), timeout=7)
                observed = await bridge.command("native-dream-arrival", destination, timeout=6)
                proof = observed.get("native_dream_arrival", {})
                if (not self.dream_isolated(observed, destination=destination)
                        or proof.get("actor") != native_dream.ARRIVAL or proof.get("destination") != destination
                        or None in proof.get("location", [None])):
                    raise RuntimeError("The stock dream arrival was not isolated and verified")
            elif returning:
                observed = await self.blue_arrival(bridge, {"source": current, "destination": destination,
                                                            "bed": dream_plan["return_bed"]})
            elif blue_plan:
                observed = await self.blue_arrival(bridge, blue_plan)
            elif respawn_plan:
                observed = await self.stock_respawn_marker(bridge, respawn_plan)
            elif random_plan and cube in ("green", "purple"):
                observed = await self.cube_bed_arrival(bridge, cube, destination)
            elif entrance:
                observed = await bridge.command("native-exit-arrival", entrance, timeout=6)
                if observed.get("map") != destination or observed.get("state") != "hosting":
                    raise RuntimeError("The authored arrival was acknowledged in the wrong world")
            self.last_game = observed
            self.last_seen = time.monotonic()
            if resident_dream:
                await self.ensure_dream_stack(bridge, dream_plan)
            source_driver = departure_proof[2] if departure_proof else source_frame.get("native_roster", {}).get("driver")
            if resident_travel:
                # A disconnect while OpenLevel was in flight can queue an already
                # committed source pawn. The destination may only capture its own roster.
                for character, pawn in source_guest_pawns.items():
                    for states in (self.pending_guest_saves, self.resident_guest_states):
                        queued = states.get(character)
                        if queued and queued[0] == pawn and queued[1].get("map") == current:
                            states.pop(character)
            else:
                stage = "guest_rejoin"
                await self.reopen_travel_roster(bridge, transport, roles, guests, observed, source_driver)
                if dream_plan:
                    await self.ensure_dream_stack(bridge, dream_plan)
                self.zone_epoch = uuid.uuid4().hex
                self.zone_fade_from = current if stock_loading else None
                self.marker_ready = False
            candidate = native_gold.arrive(self.party, gold_guid, observed["map"]) if gold_guid else None
            if wipe_travel:
                candidate = self.resident_wipe.checkpoint_party(self, wipe_travel)
            if blue_plan:
                candidate = native_blue.arrive(self.party, blue_plan["guid"], observed["map"])
            if random_plan:
                candidate = DRAW_CUBES[cube].arrive(self.party, itinerary["guid"], observed["map"])
            if dream_plan:
                candidate = native_dream.finished(self.party) if returning else native_dream.arrived(self.party, time.time())
            if matrix_plan:
                candidate = native_matrix.arrive(self.party, matrix_plan["id"], destination)
            if self.party.get(native_loot.KEY_UNLOCKS):
                candidate = candidate if candidate is not None else party.load_party(self.party)
                candidate.pop(native_loot.KEY_UNLOCKS, None)
            stage = "destination_checkpoint"
            revision = await self.checkpoint_native(bridge, candidate)
            if candidate is not None:
                self.party = candidate
            if resident_travel:
                stage = "guest_rejoin"
                return_generations = ({character: committed_guests[character] for character in characters}
                                      if wipe_travel else committed_guests)
                await self.reopen_travel_roster(
                    bridge, transport, roles, guests, observed, source_driver, committed=return_generations,
                )
                self.zone_epoch = wipe_travel.epoch if wipe_travel else uuid.uuid4().hex
                self.zone_fade_from = current if resident_guest_loading else None
                self.marker_ready = False
        except (OSError, RuntimeError, ValueError) as error:
            with contextlib.suppress(OSError, RuntimeError, ValueError):
                last_frame = bridge.snapshot() or {}
                last_arrival = last_frame.get("native_authored_arrival") or {}
                last_pawn = last_frame.get("pawns", {}).get("local", {})
                self.control.event("zone_travel_failed", source=current, destination=destination, stage=stage,
                                   reason=str(error)[:256],
                                   observed_map=last_frame.get("map"), observed_state=last_frame.get("state"),
                                   host_pawn=bool(last_pawn), arrival_placement=last_arrival.get("placement"),
                                   arrival_actor=last_arrival.get("actor"),
                                   diagnostic=last_frame.get("diagnostic"),
                                   status_error=bridge.status_error)
            self.stopping = True
            raise
        finally:
            if stock_loading or resident_guest_loading:
                self.loading_zone = None
            if stock_loading:
                with contextlib.suppress(OSError, RuntimeError, ValueError):
                    await bridge.command("native-zone-loading-clear", destination, timeout=2)
        arrival = observed.get("native_authored_arrival") if (authored_plan or scripted or resident_dream or resident_matrix) else None
        self.control.event("zone_travel_ready", source=current, destination=destination,
                           entrance=entrance, epoch=self.zone_epoch, revision=revision,
                           **({"authored_arrival": arrival} if arrival else {}))
        return {"ok": True, "map": destination, "entrance": entrance,
                "travel_epoch": self.zone_epoch, "revision": revision}

    async def reopen_travel_roster(self, bridge: Bridge, transport, roles: dict[str, str], guests: dict[str, dict],
                                  observed: dict, source_driver: str | None, *,
                                  committed: dict[str, dict] | None = None) -> None:
        returning_guests = self.enrollment is not None and any(role != "host" for role in roles)
        hold = transport.hold_game_routes() if transport and returning_guests else contextlib.nullcontext()
        with hold:
            if returning_guests:
                # The destination can report hosting before its native roster becomes readable.
                destination = observed["map"]
                arrival_sequence = observed["sequence"]
                arrival_pawn = observed.get("pawns", {}).get("local", {}).get("name")

                def listener_ready(frame):
                    sequence = frame.get("sequence")
                    if type(sequence) is not int or sequence < arrival_sequence:
                        return False
                    if self.resident_native_host:
                        self._raise_if_returned_to_title(frame)
                    try:
                        census = _census(frame)
                    except ValueError:
                        return False
                    pawn = frame.get("pawns", {}).get("local", {}).get("name")
                    return (census.map == destination and census.driver != source_driver and not census.connections
                            and isinstance(pawn, str) and bool(pawn)
                            and (arrival_pawn is None or pawn == arrival_pawn))

                if not listener_ready(self.last_game):
                    self.last_game = await bridge.wait_for(listener_ready, timeout=7)
                    self.last_seen = time.monotonic()
            if committed is None:
                await self.reopen_zone_guests(transport, roles, guests)
            else:
                await self.reopen_zone_guests(transport, roles, guests, committed=committed)

    async def authored_arrival(self, bridge: Bridge, route: AuthoredRoute) -> dict:
        tag = getattr(route, "arrival_entrance", None) or route.entrance
        door = route.kind == "door" and not route.discovered
        deadline = time.monotonic() + 2
        while True:
            try:
                snapshot = await bridge.command("native-authored-arrival", tag, route.kind,
                                                route.arrival_actor if door else "-", timeout=7)
            except (OSError, RuntimeError, ValueError) as error:
                self.control.event("native_authored_arrival_failed", map=route.destination, entrance=tag, reason=str(error)[:256])
                raise
            proof = snapshot.get("native_authored_arrival", {})
            if (door or snapshot.get("state") != "hosting" or snapshot.get("map") != route.destination
                    or proof.get("destination") != route.destination
                    or proof.get("placement") != "stock-spawn:entrance-unavailable" or time.monotonic() >= deadline):
                break
            # Streamed actors may become visible a few frames after the listener.
            await asyncio.sleep(0.2)
        return self.verify_authored_arrival(snapshot, route)

    def verify_authored_arrival(self, snapshot: dict, route: AuthoredRoute) -> dict:
        tag = getattr(route, "arrival_entrance", None) or route.entrance
        door = route.kind == "door" and not route.discovered
        proof = snapshot.get("native_authored_arrival", {})
        basename = route.destination.rsplit("/", 1)[-1]
        level = f"{route.destination}.{basename}:PersistentLevel."
        actor, placement = proof.get("actor"), proof.get("placement")
        fallback = not door and placement in (
            "stock-spawn:duplicate-entrance-tag", "stock-spawn:entrance-unavailable",
            "stock-spawn:entrance-not-standalone", "stock-spawn:arrival-door-unavailable", "stock-spawn:arrival-arrow-unavailable",
        )
        if fallback:
            matches = actor and actor == snapshot.get("pawns", {}).get("local", {}).get("name")
        elif door:
            matches = actor == f"Dungeon_TransitionDoor_BP_C {level}{route.arrival_actor}"
        elif placement == "streamed-arrow":
            # The game-thread reply already checked the exact visible sublevel in this world.
            matches = isinstance(actor, str) and len(actor) <= 512 and re.fullmatch(
                r"[A-Za-z0-9_-]+_C /(?:[A-Za-z0-9_-]+/)*[A-Za-z0-9_-]+\.[A-Za-z0-9_-]+"
                r":PersistentLevel\.[A-Za-z0-9_-]+", actor) and not actor.split(" ", 1)[1].startswith(level)
        else:
            matches = placement == "arrow" and isinstance(actor, str) and re.fullmatch(
                r"[A-Za-z0-9_-]+_C " + re.escape(level) + r"[A-Za-z0-9_-]+", actor)
        if (snapshot.get("state") != "hosting" or snapshot.get("map") != route.destination
                or proof.get("destination") != route.destination or not matches
                or (door and placement != "arrow") or None in proof.get("location", [None])):
            raise RuntimeError("The stock authored arrival could not be verified")
        if fallback:
            self.control.event("native_authored_arrival_fallback", map=route.destination, entrance=tag,
                               reason=placement.split(":", 1)[1])
        return snapshot

    def interrupt_departure_reports(self, character: str) -> None:
        departure = self.departure_reports
        if departure and character in departure.participants:
            # Reconnect grace preserves the character's role. It cannot preserve an
            # in-flight departure offer that belonged to the lost connection.
            departure.interrupted = True
            self.native_request_ready.set()

    def departure_participants(self, roles: dict[str, str]) -> frozenset[str]:
        # Roles reserve a seat through reconnect grace. A disconnected guest
        # cannot answer a new offer and is saved from its retained state.
        participants = frozenset(roles.values()) - {"host"}
        if self.guest and self.guest["disconnected"] is not None:
            participants -= {self.guest["character_id"]}
        return participants

    async def settle_checkpoint_reports(self, bridge: Bridge, transport, roles: dict[str, str], *,
                                        kind: str = "exit") -> bool:
        if len(roles) < 2 or not isinstance(transport, link.HostLink):
            return True
        participants = self.departure_participants(roles)
        source = self.native_request_visit()
        epoch = source[0]
        if not party.REQUEST_ID.fullmatch(epoch):
            return False
        departure = DepartureReports(epoch, uuid.uuid4().hex, participants, set(participants))
        self.departure_reports = departure
        deadline = time.monotonic() + _DEPARTURE_SETTLE_SECONDS
        try:
            if participants:
                transport.send_gameplay_change(epoch)
            while (not departure.interrupted and not self.stopping and not self.native_checkpoint_unsafe
                   and self.native_request_visit() == source):
                queued = not self.native_requests.empty()
                remaining = deadline - time.monotonic()
                if not queued and not departure.pending:
                    return self.roles() == roles and self.departure_participants(roles) == participants
                if remaining <= 0:
                    return False
                if queued:
                    await self.service_guest_native_batch(bridge)
                else:
                    self.native_request_ready.clear()
                    try:
                        await asyncio.wait_for(self.native_request_ready.wait(), timeout=remaining)
                    except TimeoutError:
                        pass
            return False
        finally:
            self.departure_reports = None
            with contextlib.suppress(OSError):
                self.control.event("native_departure_reports_checked", epoch=epoch, kind=kind,
                                   awaiting=len(departure.pending), interrupted=departure.interrupted)

    async def qualify_discovered_destination(self, bridge: Bridge, destination: str, roles: dict[str, str]) -> dict | None:
        source = self.native_request_visit()
        leases = self.guest_lease_ids()
        transitioning = self.transitioning
        relay = self.relay if isinstance(self.relay, link.HostLink) else None

        def runtimes():
            return {guest: relay.guest_runtime_id(guest) for guest in self.native_request_peers()} if relay else {}

        peers = runtimes()

        def source_current():
            observed = bridge.snapshot()
            if observed and observed.get("sequence", 0) > self.last_game.get("sequence", 0):
                self.observe_host_frame(observed)
            return (not self.stopping and self.transitioning == transitioning and self.last_game.get("state") == "hosting"
                    and (transitioning or not getattr(self, "native_checkpoint_unsafe", False))
                    and self.native_request_visit() == source and self.roles() == roles and self.guest_lease_ids() == leases
                    and runtimes() == peers)

        async def service_source():
            if self.resident_native_host and not transitioning:
                await self.service_guest_native_batch(bridge)

        installed = await native_map_preflight.wait_for_package(
            bridge, destination, source_current=source_current, service_source=service_source)
        if not source_current():
            return {"ok": False, "error": "travel_source_changed"}
        if installed is False:
            return {"ok": False, "error": "destination_package_unavailable"}
        if installed is None:
            return {"ok": False, "error": "destination_package_unconfirmed"}
        preflight = native_map_preflight.Preflight(destination, self.zone_epoch, set(roles.values()) - {"host"})
        self.map_preflight = preflight
        try:
            if preflight.pending and relay:
                relay.send_gameplay_change(preflight.epoch)
            approved = await preflight.wait(source_current, service_source)
        finally:
            self.map_preflight = None
        if not source_current():
            return {"ok": False, "error": "travel_source_changed"}
        if not approved:
            if preflight.missing:
                return {"ok": False, "error": "guest_destination_package_unavailable",
                        "characters": sorted(preflight.missing)}
            return {"ok": False, "error": "guest_destination_package_unconfirmed",
                    "characters": sorted(preflight.pending)}
        self.allowed_maps |= {destination}
        return None

    async def travel_authored(self, bridge: Bridge, transport, route: AuthoredRoute,
                              *, exit_crossing: int | None = None) -> dict:
        resident_travel = self.resident_native_host
        if (not (self.expanded_zones or resident_travel) or self.stopping or self.transitioning or self.item_travel_pending()
                or self.last_game.get("state") != "hosting" or self.last_game.get("map") != route.source):
            return {"ok": False, "error": "authored_route_unavailable"}
        if ((route.discovered and exit_crossing is None)
                or exit_crossing is not None and not (
                    (resident_travel or route.discovered or route.kind == "overlap")
                    and self.last_game.get("native_zone_party_guard"))):
            return {"ok": False, "error": "exit_crossing_unavailable"}
        roles = self.roles()
        if resident_travel:
            if route.kind == "door" and not route.discovered and route not in AUTHORED_ROUTES:
                return {"ok": False, "error": "authored_door_destination_unverified"}
            if (getattr(self, "native_checkpoint_unsafe", False) or exit_crossing is None
                    or (route.discovered and not self.expanded_zones)
                    or (not route.discovered and route.destination not in self.allowed_maps)
                    or (not route.discovered and route not in AUTHORED_ROUTES)):
                return {"ok": False, "error": "authored_route_unavailable"}
        if route.discovered and route.destination not in AUTHORED_MAPS | EXPANDED_MAPS:
            if refusal := await self.qualify_discovered_destination(bridge, route.destination, roles):
                return refusal
        regroup_crossing = exit_crossing if route.kind == "overlap" else None
        if refusal := self.travel_refusal(route.destination, roles, exit_crossing=regroup_crossing):
            return refusal
        if resident_travel and not await self.settle_checkpoint_reports(bridge, transport, roles):
            return {"ok": False, "error": "native_departure_reports_pending"}
        self.transitioning = True
        if resident_travel:
            self._resident_travel_source = self.zone_epoch, route.source
        try:
            return await self.switch_zone(bridge, transport, route.destination, route.entrance,
                                          roles, authored_plan=route, recheck_party=True, exit_crossing=exit_crossing)
        finally:
            if resident_travel:
                self._resident_travel_source = None
            self.transitioning = False

    async def checked_cube(self, bridge: Bridge, cube: str, operation: str, guid: str) -> tuple[dict, dict]:
        game = self.last_game
        area = game.get("map")
        pawn = game.get("pawns", {}).get("local", {}).get("name")
        allowed = (native_gold.SOURCES | {GOLD_NEXUS}) & self.allowed_maps if cube == "gold" else self.allowed_maps - PLAYTEST_MAPS
        if (not native_gold.valid_guid(guid) or game.get("state") != "hosting" or not pawn
                or area not in allowed or time.monotonic() - self.last_seen > POSITION_MAX_AGE):
            raise ValueError("Cube operations require a current host pawn and an exact item GUID")
        if self.resident_native_host and cube in resident_transport.SUPPORTED:
            return await resident_transport.operate(self, bridge, cube, operation, guid)
        native_zone_lease.renew(bridge)
        snapshot = await bridge.command(f"native-{cube}-{operation}", pawn, guid, timeout=4)
        row = snapshot.get(f"native_{cube}", {})
        if (snapshot.get("state") != "hosting" or snapshot.get("map") != area
                or snapshot.get("pawns", {}).get("local", {}).get("name") != pawn
                or row.get("operation") != operation or row.get("map") != area or row.get("pawn") != pawn
                or row.get("guid") != guid or row.get("state") not in CUBE_RESULTS[operation]):
            raise RuntimeError("The game did not acknowledge the exact cube operation")
        return snapshot, row

    async def activate_gold(self, bridge: Bridge, transport, request: native_gold.GoldRequest) -> dict:
        if (not self.native_zones or GOLD_NEXUS not in self.allowed_maps or self.stopping or self.transitioning
                or request.source not in native_gold.SOURCES or request.source not in self.allowed_maps
                or self.last_game.get("map") != request.source
                or self.last_game.get("state") != "hosting" or request.entry not in native_gold.INVENTORY_ENTRIES
                or not native_gold.valid_guid(request.guid)
                or self.last_game.get("pawns", {}).get("local", {}).get("name") != request.pawn):
            return {"ok": False, "error": "gold_scope_unavailable"}
        history = native_gold.ledger(self.party)
        if request.guid in history["spent"]:
            return {"ok": False, "error": "gold_already_spent"}
        if self.item_travel_pending():
            return {"ok": False, "error": "gold_travel_pending"}
        if self.party["players"]["host"]["downed"]:
            return {"ok": False, "error": "actor_downed"}
        if refusal := self.travel_refusal(GOLD_NEXUS, self.roles()):
            return refusal
        if (transport is not None and self.resident_native_host
                and not await self.settle_checkpoint_reports(bridge, transport, self.roles(), kind="gold")):
            return {"ok": False, "error": "native_departure_reports_pending"}
        self.transitioning = True
        if self.resident_native_host:
            self._resident_travel_source = self.zone_epoch, request.source
        try:
            snapshot, item = await self.checked_cube(bridge, "gold", "inspect", request.guid)
            if item["state"] != "present":
                return {"ok": False, "error": "gold_item_unavailable"}
            self.last_game = snapshot
            self.last_seen = time.monotonic()
            if refusal := self.travel_refusal(GOLD_NEXUS, self.roles()):
                return refusal
            candidate = native_gold.begin(self.party, request.guid, request.source)
            await self.checkpoint_native(bridge, candidate)
            self.party = candidate
            return await self.resume_gold(bridge, transport, recovery=False)
        finally:
            if self.resident_native_host:
                self._resident_travel_source = None
            self.transitioning = False

    async def resume_gold(self, bridge: Bridge, transport, *, recovery: bool) -> dict:
        pending = native_gold.ledger(self.party)["pending"]
        try:
            if (not pending or self.last_game.get("map") != pending["source"]
                    or not self.native_zones or pending["destination"] not in self.allowed_maps):
                raise RuntimeError("Cannot recover Golden Cube travel from the current campaign map")
            try:
                snapshot, item = await self.checked_cube(bridge, "gold", "debit", pending["guid"])
            except (LocalCommandNotSubmitted, LocalCommandReplyUnavailable, TimeoutError) as error:
                if not self.resident_native_host:
                    raise
                return {"ok": False, "error": str(error), "pending": True}
            if item["state"] != "removed" and not recovery:
                raise RuntimeError("The committed Golden Cube could not be removed from the active inventory")
            self.last_game = snapshot
            self.last_seen = time.monotonic()
            result = await self.switch_zone(bridge, transport, pending["destination"], pending["entrance"],
                                            self.roles(), gold_guid=pending["guid"])
            if self.resident_native_host and not result["ok"]:
                return {**result, "pending": True}
        except (OSError, RuntimeError, ValueError):
            self.stopping = True
            raise
        with contextlib.suppress(OSError):
            self.control.event("gold_travel_recovered" if recovery else "gold_travel_completed", guid=pending["guid"],
                               debit=item["state"], map=result["map"], revision=result["revision"])
        return result

    async def blue_route(self, bridge: Bridge, operation: str, *arguments: str) -> tuple[dict, dict]:
        game = self.last_game
        source = game.get("map")
        pawn = game.get("pawns", {}).get("local", {}).get("name")
        if not pawn or game.get("state") != "hosting" or source not in self.allowed_maps:
            raise RuntimeError("The authoritative Blue Cube routing pawn is unavailable")
        if self.resident_native_host and operation == "native-blue-route" and not arguments:
            return await resident_transport.saved_rest(self, bridge)
        snapshot = await bridge.command(operation, pawn, *arguments, timeout=4)
        route = snapshot.get("native_blue_route", {})
        if (route.get("source") != source or route.get("pawn") != pawn or snapshot.get("map") != source
                or snapshot.get("state") != "hosting"
                or not native_blue.valid_rest(source, route.get("destination"), route.get("bed"))):
            raise RuntimeError("The host's exact stock rest destination could not be verified")
        return snapshot, route

    async def blue_arrival(self, bridge: Bridge, pending: dict, *, staying: bool = False) -> dict:
        destination, bed = pending["destination"], pending["bed"]
        authorization = (pending["guid"],) if staying else ()
        snapshot = await bridge.command("native-blue-arrival", destination, bed or "-", *authorization, timeout=6)
        proof = snapshot.get("native_blue_arrival", {})
        if (proof.get("destination") != destination or snapshot.get("map") != destination
                or snapshot.get("state") != "hosting" or not proof.get("actor")
                or not native_blue.valid_rest(pending["source"], destination, proof.get("bed"))
                or (bed and proof["bed"] != bed)
                or proof.get("placement") not in ("arrow", "alternate")
                or len(proof.get("location", [])) != 3 or any(axis is None for axis in proof["location"])):
            raise RuntimeError("The verified Blue Cube rest placement did not match the committed destination")
        return snapshot

    async def activate_blue(self, bridge: Bridge, transport, request: native_gold.GoldRequest) -> dict:
        if (not self.native_zones or self.stopping or self.transitioning or request.source not in self.allowed_maps
                or request.source in PLAYTEST_MAPS
                or self.last_game.get("map") != request.source or self.last_game.get("state") != "hosting"
                or request.entry not in native_gold.INVENTORY_ENTRIES or not native_gold.valid_guid(request.guid)
                or self.last_game.get("pawns", {}).get("local", {}).get("name") != request.pawn):
            return {"ok": False, "error": "blue_scope_unavailable"}
        if request.guid in native_blue.ledger(self.party)["spent"]:
            return {"ok": False, "error": "blue_already_spent"}
        if self.item_travel_pending():
            return {"ok": False, "error": "item_travel_pending"}
        if self.party["players"]["host"]["downed"]:
            return {"ok": False, "error": "actor_downed"}
        if (transport is not None and self.resident_native_host
                and not await self.settle_checkpoint_reports(bridge, transport, self.roles(), kind="blue")):
            return {"ok": False, "error": "native_departure_reports_pending"}
        self.transitioning = True
        if self.resident_native_host:
            self._resident_travel_source = self.zone_epoch, request.source
        try:
            _, item = await self.checked_cube(bridge, "blue", "inspect", request.guid)
            if item["state"] != "present":
                return {"ok": False, "error": "blue_item_unavailable"}
            snapshot, route = await self.blue_route(bridge, "native-blue-route")
            if snapshot.get("pawns", {}).get("local", {}).get("name") != request.pawn:
                return {"ok": False, "error": "blue_scope_unavailable"}
            self.last_game = snapshot
            self.last_seen = time.monotonic()
            destination = route["destination"]
            roles = self.roles()
            if (self.resident_native_host and destination != request.source
                    and destination not in AUTHORED_MAPS | EXPANDED_MAPS):
                if refusal := await self.qualify_discovered_destination(bridge, destination, roles):
                    return refusal
            if refusal := self.travel_refusal(destination, roles, staying=destination == request.source):
                return refusal
            if self.resident_native_host and destination == request.source:
                preview = resident_transport.Travel("blue", request.guid, request.source, destination, "Bed", route["bed"])
                try:
                    await resident_transport.preflight_same_map(bridge, self.native_profile.id, preview)
                except (OSError, RuntimeError, TimeoutError) as error:
                    return {"ok": False, "error": str(error)}
            candidate = native_blue.begin(self.party, request.guid, request.source, destination, route["bed"])
            await self.checkpoint_native(bridge, candidate)
            self.party = candidate
            return await self.resume_blue(bridge, transport, recovery=False)
        finally:
            if self.resident_native_host:
                self._resident_travel_source = None
            self.transitioning = False

    async def resume_blue(self, bridge: Bridge, transport, *, recovery: bool) -> dict:
        pending = native_blue.ledger(self.party)["pending"]
        try:
            if not pending or self.last_game.get("map") != pending["source"] or not self.native_zones:
                raise RuntimeError("Cannot recover Blue Cube travel from the current campaign map")
            if self.resident_native_host:
                try:
                    _, route = await self.blue_route(bridge, "native-blue-route")
                except (OSError, RuntimeError, TimeoutError) as error:
                    return {"ok": False, "error": str(error), "pending": True}
                if (route["destination"], route["bed"]) != (pending["destination"], pending["bed"]):
                    return {"ok": False, "error": "scripted_travel_rest_route_changed", "pending": True}
                destination = pending["destination"]
                if (destination not in self.allowed_maps or recovery and destination != pending["source"]
                        and destination not in AUTHORED_MAPS | EXPANDED_MAPS):
                    if refusal := await self.qualify_discovered_destination(bridge, destination, self.roles()):
                        return {**refusal, "pending": True}
            if pending["destination"] not in self.allowed_maps:
                raise RuntimeError("Cannot recover Blue Cube travel to an unavailable campaign map")
            if recovery and (refusal := self.travel_refusal(
                    pending["destination"], self.roles(), staying=pending["destination"] == pending["source"])):
                return {**refusal, "pending": True}
            try:
                snapshot, item = await self.checked_cube(bridge, "blue", "debit", pending["guid"])
            except (LocalCommandNotSubmitted, LocalCommandReplyUnavailable, TimeoutError) as error:
                if not self.resident_native_host:
                    raise
                return {"ok": False, "error": str(error), "pending": True}
            if item["state"] != "removed" and not recovery:
                raise RuntimeError("The committed Blue Cube could not be removed from the active inventory")
            self.last_game = snapshot
            self.last_seen = time.monotonic()
            roles = self.roles()
            if pending["destination"] != pending["source"] or self.resident_native_host:
                result = await self.switch_zone(bridge, transport, pending["destination"], "Bed", roles,
                                                blue_plan=pending)
                if self.resident_native_host and not result["ok"]:
                    return {**result, "pending": True}
            else:
                result = await self.place_blue_party(bridge, pending, roles)
        except (OSError, RuntimeError, ValueError):
            self.stopping = True
            raise
        with contextlib.suppress(OSError):
            self.control.event("blue_travel_recovered" if recovery else "blue_travel_completed", guid=pending["guid"],
                               debit=item["state"], arrival=self.last_game.get(
                                   "native_authored_arrival" if self.resident_native_host else "native_blue_arrival"), **result)
        return result

    async def place_blue_party(self, bridge: Bridge, pending: dict, roles: dict[str, str]) -> dict:
        arrival = await self.blue_arrival(bridge, pending, staying=True)
        await self.place_party_in_zone(bridge, roles, arrival)
        candidate = native_blue.arrive(self.party, pending["guid"], self.last_game["map"])
        revision = await self.checkpoint_native(bridge, candidate)
        self.party = candidate
        return {"ok": True, "map": self.last_game["map"], "entrance": "Bed", "travel_epoch": self.zone_epoch,
                "revision": revision, "in_zone": True}

    async def place_party_in_zone(self, bridge: Bridge, roles: dict[str, str], arrival: dict) -> None:
        self.last_game = arrival
        self.last_seen = time.monotonic()
        if "guest" in roles:
            guest = self.last_game.get("pawns", {}).get("guest", {})
            if not guest or guest.get("name") != self.guest_pawn:
                raise RuntimeError("The active guest could not be verified for the same-map arrival")
            restored = await self.place_new_guest(bridge, guest)
            if restored:
                self.last_game = restored
                self.last_seen = time.monotonic()
            pawns = self.authoritative_pawns(roles)
            host, peer = pawns.get("host"), pawns.get(roles["guest"])
            if not host or not peer or math.dist(host["location"], peer["location"]) > party.INTERACT_RANGE:
                raise RuntimeError("The guest could not be placed by the host's verified arrival")

    async def place_resident_scripted_party(self, bridge: Bridge, roles, route) -> dict:
        if self.roles() != roles:
            return {"ok": False, "error": "scripted_travel_warp_roster_changed", "pending": True}
        if refusal := self.travel_refusal(route.destination, roles, staying=True):
            return {**refusal, "pending": True}
        try:
            prior_roster = self.travel_party_proof(roles)
        except (KeyError, ValueError):
            return {"ok": False, "error": "native_roster_unavailable", "pending": True}

        required = frozenset(roles.values()) - {"host"}
        revision = await self.checkpoint_native(bridge, require_guest_frames=required)
        try:
            if self.roles() != roles or self.travel_party_proof(roles) != prior_roster:
                return {"ok": False, "error": "scripted_travel_warp_roster_changed", "pending": True}
            host_slot, guests = self.committed_travel_departure(revision, route.source, prior_roster[2])
        except (KeyError, ValueError):
            return {"ok": False, "error": "native_roster_unavailable", "pending": True}

        scope = self.native_profile.id
        args = route.arguments(scope, host_slot)
        for character, frame in guests.items():
            args.extend((character, frame["slot"]))
        try:
            placed = await bridge.command(resident_transport.TRAVEL, *args, timeout=5, update_status=False)
        except (LocalCommandNotSubmitted, LocalCommandReplyUnavailable, TimeoutError) as error:
            return {"ok": False, "error": str(error), "pending": True}
        except RuntimeError as error:
            if str(error).startswith("scripted_travel_"):
                return {"ok": False, "error": str(error), "pending": True}
            raise
        if placed.get("ack", {}).get("message") != f"stock {route.kind} cube party warped":
            raise RuntimeError("The game did not acknowledge the exact party warp")

        expected_pawn = self.last_game.get("pawns", {}).get("local", {}).get("name")
        try:
            observed = await bridge.wait_for(
                lambda game: game["sequence"] > placed["sequence"] and game.get("state") == "hosting"
                and game.get("map") == route.destination and game.get("save_scope") == scope
                and game.get("pawns", {}).get("local", {}).get("name") == expected_pawn
                and game.get("native_authored_arrival"), timeout=3)
        except TimeoutError:
            return {"ok": False, "error": "scripted_travel_warp_readback_waiting", "pending": True}
        route.verify_arrival(observed)
        self.last_game, self.last_seen = observed, time.monotonic()
        try:
            if self.roles() != roles or self.travel_party_proof(roles) != prior_roster:
                return {"ok": False, "error": "scripted_travel_warp_roster_changed", "pending": True}
        except (KeyError, ValueError):
            return {"ok": False, "error": "native_roster_unavailable", "pending": True}
        # The native warp verifies each pawn before publishing its receipt.
        # Players can move away while that receipt reaches the worker.
        module = native_blue if route.kind == "blue" else DRAW_CUBES[route.kind]
        candidate = module.arrive(self.party, route.guid, route.destination)
        revision = await self.checkpoint_native(bridge, candidate, require_guest_frames=required)
        self.party = candidate
        self.control.event(f"native_resident_{route.kind}_warp", map=route.destination, guid=route.guid, players=len(roles),
                           revision=revision, entrance=route.entrance)
        return {"ok": True, "map": route.destination, "entrance": route.entrance, "in_zone": True,
                "revision": revision, "travel_epoch": self.zone_epoch}

    async def activate_red(self, bridge: Bridge, transport, request: native_gold.GoldRequest) -> dict:
        return await self.activate_random_cube(bridge, transport, request, "red")

    async def activate_green(self, bridge: Bridge, transport, request: native_gold.GoldRequest) -> dict:
        return await self.activate_random_cube(bridge, transport, request, "green")

    async def activate_random_cube(self, bridge: Bridge, transport, request: native_gold.GoldRequest, cube: str) -> dict:
        module = DRAW_CUBES[cube]
        if (not self.native_zones or self.stopping or self.transitioning or request.source not in RANDOM_CUBE_SOURCES
                or request.source not in self.allowed_maps
                or self.last_game.get("map") != request.source or self.last_game.get("state") != "hosting"
                or request.entry not in native_gold.INVENTORY_ENTRIES or not native_gold.valid_guid(request.guid)
                or self.last_game.get("pawns", {}).get("local", {}).get("name") != request.pawn):
            return {"ok": False, "error": f"{cube}_scope_unavailable"}
        if request.guid in module.ledger(self.party)["spent"]:
            return {"ok": False, "error": f"{cube}_already_spent"}
        if self.item_travel_pending():
            return {"ok": False, "error": "item_travel_pending"}
        if self.party["players"]["host"]["downed"]:
            return {"ok": False, "error": "actor_downed"}
        if (transport is not None and self.resident_native_host
                and not await self.settle_checkpoint_reports(bridge, transport, self.roles(), kind=cube)):
            return {"ok": False, "error": "native_departure_reports_pending"}
        self.transitioning = True
        if self.resident_native_host:
            self._resident_travel_source = self.zone_epoch, request.source
        try:
            snapshot, item = await self.checked_cube(bridge, cube, "inspect", request.guid)
            if item["state"] != "present":
                return {"ok": False, "error": f"{cube}_item_unavailable"}
            eligible = ()
            if cube == "green" and self.resident_native_host:
                snapshot, eligible = await resident_transport.green_options(self, bridge)
            elif cube == "green":
                snapshot = await bridge.command("native-green-options", request.pawn, timeout=4)
                proof = snapshot.get("native_green_options", {})
                if (snapshot.get("state") != "hosting" or snapshot.get("map") != request.source
                        or proof.get("source") != request.source or proof.get("pawn") != request.pawn):
                    raise RuntimeError("The active host's Green Cube candidates could not be verified")
                eligible = native_green.candidates(proof.get("reputation", {}))
                if tuple(proof.get("destinations", ())) != eligible:
                    raise RuntimeError("The native Green Cube draw set did not match stock reputation rules")
            self.last_game = snapshot
            self.last_seen = time.monotonic()
            # Check the full roster before making the one stock-weighted draw.
            if refusal := self.travel_refusal(request.source, self.roles(), staying=True):
                return refusal
            destination = native_green.draw(eligible) if cube == "green" else module.draw()
            if self.resident_native_host:
                staying = destination == request.source
                if refusal := self.travel_refusal(destination, self.roles(), staying=staying):
                    return refusal
                if staying:
                    preview = resident_transport.Travel(cube, request.guid, request.source, destination, module.ARRIVAL)
                    try:
                        await resident_transport.preflight_same_map(bridge, self.native_profile.id, preview)
                    except (OSError, RuntimeError, TimeoutError) as error:
                        return {"ok": False, "error": str(error)}
            candidate = module.begin(self.party, request.guid, request.source, destination)
            await self.checkpoint_native(bridge, candidate)
            self.party = candidate
            return await self.resume_random_cube(bridge, transport, cube, recovery=False)
        finally:
            if self.resident_native_host:
                self._resident_travel_source = None
            self.transitioning = False

    async def resume_red(self, bridge: Bridge, transport, *, recovery: bool) -> dict:
        return await self.resume_random_cube(bridge, transport, "red", recovery=recovery)

    async def resume_green(self, bridge: Bridge, transport, *, recovery: bool) -> dict:
        return await self.resume_random_cube(bridge, transport, "green", recovery=recovery)

    async def resume_random_cube(self, bridge: Bridge, transport, cube: str, *, recovery: bool) -> dict:
        module = DRAW_CUBES[cube]
        pending = module.ledger(self.party)["pending"]
        try:
            if (not pending or not self.native_zones or self.last_game.get("map") != pending["source"]
                    or pending["destination"] not in self.allowed_maps):
                raise RuntimeError(f"The committed {cube} cube draw is out of scope")
            guid, destination = pending["guid"], pending["destination"]
            try:
                snapshot, item = await self.checked_cube(bridge, cube, "debit", guid)
            except (LocalCommandNotSubmitted, LocalCommandReplyUnavailable, TimeoutError) as error:
                if not self.resident_native_host:
                    raise
                return {"ok": False, "error": str(error), "pending": True}
            if item["state"] != "removed" and not recovery:
                raise RuntimeError(f"The committed {cube} cube could not be removed from the active inventory")
            self.last_game = snapshot
            self.last_seen = time.monotonic()
            roles = self.roles()
            if destination != pending["source"] or self.resident_native_host:
                result = await self.switch_zone(bridge, transport, destination, module.ARRIVAL, roles,
                                                random_plan=(cube, pending))
                if self.resident_native_host and not result["ok"]:
                    return {**result, "pending": True}
            else:
                arrival = (await self.cube_bed_arrival(bridge, cube, destination, guid) if cube in ("green", "purple") else
                           await bridge.command("native-red-arrival", destination, guid, timeout=6))
                if arrival.get("state") != "hosting" or arrival.get("map") != destination:
                    raise RuntimeError("The same-map cube arrival belongs to the wrong world")
                await self.place_party_in_zone(bridge, roles, arrival)
                candidate = module.arrive(self.party, guid, destination)
                revision = await self.checkpoint_native(bridge, candidate)
                self.party = candidate
                result = {"ok": True, "map": destination, "entrance": module.ARRIVAL, "revision": revision,
                          "travel_epoch": self.zone_epoch, "in_zone": True}
        except (OSError, RuntimeError, ValueError):
            self.stopping = True
            raise
        with contextlib.suppress(OSError):
            self.control.event(f"{cube}_travel_recovered" if recovery else f"{cube}_travel_completed", guid=guid,
                               debit=item["state"], **result)
        return result

    async def cube_bed_arrival(self, bridge: Bridge, cube: str, destination: str, guid: str | None = None) -> dict:
        snapshot = await bridge.command(f"native-{cube}-arrival", destination, *((guid,) if guid else ()), timeout=6)
        arrival = snapshot.get(f"native_{cube}_arrival", {})
        if (snapshot.get("state") != "hosting" or snapshot.get("map") != destination
                or arrival.get("destination") != destination or not arrival.get("actor")
                or arrival.get("placement") not in ("arrow", "alternate", "start")
                or len(arrival.get("location", [])) != 3 or None in arrival["location"]):
            raise RuntimeError(f"The {cube.title()} Cube stock arrival could not be verified")
        return snapshot

    @staticmethod
    def dream_isolated(game: dict, *, destination: str | None = None) -> bool:
        guard = game.get("native_dream_isolation", {})
        area = game.get("map")
        profile = native_dream.PROFILES.get(area)
        return (game.get("state") == "hosting" and profile is not None
                and destination in (None, area) and guard.get("map") == area
                and guard.get("state") == "ready" and guard.get("actor") == profile.actor)

    async def stardust_operation(self, bridge: Bridge, operation: str, guid: str, *arguments: str,
                                 kind: str = "stardust") -> tuple[dict, dict]:
        game = self.last_game
        area = game.get("map")
        pawn = game.get("pawns", {}).get("local", {}).get("name")
        if (not native_gold.valid_guid(guid) or not pawn or game.get("state") != "hosting"
                or kind not in native_dream.BASE_SECONDS or area not in self.allowed_maps or area in PLAYTEST_MAPS
                or time.monotonic() - self.last_seen > POSITION_MAX_AGE):
            raise ValueError("Stardust requires the active host pawn and an exact stack GUID")
        if self.resident_native_host:
            quantity = int(arguments[0]) if arguments else 0
            payload = arguments[1] if len(arguments) == 2 else ""
            snapshot, row = await resident_transport.operate(
                self, bridge, kind, operation, guid, quantity=quantity, payload=payload)
        else:
            native_zone_lease.renew(bridge)
            snapshot = await bridge.command(f"native-{kind}-{operation}", pawn, guid, *arguments, timeout=4)
            row = snapshot.get("native_" + kind.replace("-", "_"), {})
        quantity = row.get("quantity")
        if (snapshot.get("state") != "hosting" or snapshot.get("map") != area
                or snapshot.get("pawns", {}).get("local", {}).get("name") != pawn
                or row.get("operation") != operation or row.get("map") != area or row.get("pawn") != pawn
                or row.get("guid") != guid or row.get("state") not in STARDUST_RESULTS[operation]
                or type(quantity) is not int or not 0 <= quantity <= native_dream.MAX_STACK):
            raise RuntimeError("The game did not acknowledge the exact Stardust operation")
        self.last_game = snapshot
        self.last_seen = time.monotonic()
        return snapshot, row

    async def ensure_dream_stack(self, bridge: Bridge, trip: dict) -> None:
        guid, remaining, kind = trip["guid"], trip["before"] - 1, trip["kind"]
        _, item = await self.stardust_operation(bridge, "inspect", guid, kind=kind)
        if item["quantity"] == remaining:
            if (remaining == 0 and item["state"] == "absent") or (
                remaining and item["state"] == "present" and item["payload"] == trip["payload"]
            ):
                return
        if item["state"] != "absent" or not remaining or trip["payload"] != native_dream.STACK_PAYLOADS[kind]:
            raise RuntimeError("The native Stardust remainder conflicts with the committed quantity")
        _, restored = await self.stardust_operation(bridge, "restore", guid, str(remaining), trip["payload"], kind=kind)
        if restored["quantity"] != remaining:
            raise RuntimeError("The native Stardust remainder could not be restored exactly")

    async def activate_stardust(self, bridge: Bridge, transport, request: native_gold.GoldRequest, *,
                                kind: str = "stardust") -> dict:
        source = request.source
        if (not self.native_zones or self.native_profile is None or self.stopping or self.transitioning
                or source not in self.allowed_maps
                or self.last_game.get("map") != source
                or self.last_game.get("state") != "hosting" or request.entry not in native_gold.INVENTORY_ENTRIES
                or self.last_game.get("pawns", {}).get("local", {}).get("name") != request.pawn):
            return {"ok": False, "error": "stardust_scope_unavailable"}
        active = native_dream.visit(self.party)
        continuing = bool(active and active["phase"] == "visiting" and active["destination"] == source
                          and (active["deadline"] is None or time.time() < active["deadline"])
                          and self.dream_isolated(self.last_game, destination=source)
                          and not self.last_game["native_dream_isolation"]["early_requested"])
        if (source in native_dream.PROFILES and not continuing) or (self.item_travel_pending() and not continuing):
            return {"ok": False, "error": "item_travel_pending"}
        if self.party["players"]["host"]["downed"]:
            return {"ok": False, "error": "actor_downed"}
        if (transport is not None and self.resident_native_host
                and not await self.settle_checkpoint_reports(bridge, transport, self.roles(), kind=kind)):
            return {"ok": False, "error": "native_departure_reports_pending"}
        self.transitioning = True
        if self.resident_native_host:
            self._resident_travel_source = self.zone_epoch, source
        try:
            _, item = await self.stardust_operation(bridge, "inspect", request.guid, kind=kind)
            if item["state"] != "present" or not item["quantity"]:
                return {"ok": False, "error": "stardust_stack_unavailable"}
            if item["quantity"] > 1 and item["payload"] != native_dream.STACK_PAYLOADS[kind]:
                return {"ok": False, "error": "unqualified_stardust_stack"}
            if self.resident_native_host:
                snapshot, route = await native_resident_dream.route(self, bridge, kind)
            else:
                snapshot = await bridge.command("native-dream-route", request.pawn, kind, timeout=5)
                route = snapshot.get("native_dream_route", {})
            destination = native_dream.destination_for(source, route.get("tarot"))
            profile = native_dream.PROFILES.get(destination)
            if (snapshot.get("state") != "hosting" or snapshot.get("map") != source
                    or route.get("source") != source or route.get("destination") != destination
                    or not profile or destination not in self.allowed_maps or route.get("kind") != kind
                    or route.get("pawn") != request.pawn or route.get("arrival") != native_dream.ARRIVAL
                    or route.get("visit_seconds") != profile.duration(kind)
                    or route.get("startup_seconds") != profile.startup or route.get("fade_seconds") != profile.fade
                    or not native_blue.valid_rest(source, route.get("return_map"), route.get("return_bed"))):
                return {"ok": False, "error": "stardust_route_unavailable"}
            if continuing and (
                (active["deadline"] is not None and time.time() >= active["deadline"])
                or not self.dream_isolated(snapshot, destination=source)
                or snapshot["native_dream_isolation"]["early_requested"]
                or (active["return_map"], active["return_bed"]) != (route["return_map"], route["return_bed"])
            ):
                return {"ok": False, "error": "stardust_continuation_unavailable"}
            self.last_game = snapshot
            self.last_seen = time.monotonic()
            roles = self.roles()
            if self.resident_native_host and route["return_map"] not in self.allowed_maps:
                if refusal := await self.qualify_discovered_destination(bridge, route["return_map"], roles):
                    return refusal
            if refusal := self.travel_refusal(destination, roles):
                return refusal
            proposed = native_dream.begin(self.party, request.guid, item["quantity"], item["payload"],
                                          route["return_map"], route["return_bed"], source=source, kind=kind,
                                          tarot=route["tarot"])
            await self.checkpoint_native(bridge, proposed)
            self.party = proposed
            return await self.depart_dream(bridge, transport, recovery=False)
        finally:
            if self.resident_native_host:
                self._resident_travel_source = None
            self.transitioning = False

    async def depart_dream(self, bridge: Bridge, transport, *, recovery: bool) -> dict:
        trip = native_dream.visit(self.party)
        resident = self.resident_native_host
        try:
            if not trip or trip["phase"] != "departing" or self.last_game.get("map") != trip["source"]:
                raise RuntimeError("The committed Stardust departure is out of scope")
            if holds := self.smg_holds:
                await holds.settle(bridge, stop_all=True)
            if resident:
                self.resident_dream_uncommitted = trip["id"]
            self.native_checkpoint_unsafe = True
            guid, kind, destination = trip["guid"], trip["kind"], trip["destination"]
            if recovery and trip["before"] > 1:
                _, item = await self.stardust_operation(bridge, "inspect", guid, kind=kind)
                if item["state"] == "absent":
                    await self.ensure_dream_stack(bridge, trip)
            _, debit = await self.stardust_operation(bridge, "debit", guid, str(trip["before"]), kind=kind)
            if debit["quantity"] != trip["before"] - 1 or (not recovery and debit["state"] == "already_debited"):
                raise RuntimeError("The committed Stardust use did not remove exactly one unit")
            source_flushed = False
            if trip["effects"] == "pending":
                self.resident_dream_presenting = resident and not recovery
                try:
                    source_flushed = await self.commit_dream_effects(bridge, trip, present=not recovery)
                finally:
                    self.resident_dream_presenting = False
                trip = native_dream.visit(self.party)
            if resident:
                # The source checkpoint now includes both the stock debit and effects receipt.
                self.resident_dream_uncommitted = None
                self.native_checkpoint_unsafe = False
            result = await self.switch_zone(bridge, transport, destination, native_dream.ARRIVAL, self.roles(),
                                            dream_plan=trip, source_flushed=source_flushed)
            self.native_checkpoint_unsafe = False
        except (OSError, RuntimeError, ValueError) as error:
            if (resident and not self.stopping and trip and self.last_game.get("map") == trip["source"]
                    and self.last_game.get("state") == "hosting"
                    and str(error) != "mutation_unverified_native_dream_effects"):
                return {"ok": False, "error": str(error), "pending": True}
            self.stopping = True
            raise
        with contextlib.suppress(OSError):
            self.control.event("stardust_visit_recovered" if recovery else "stardust_visit_started", id=trip["id"],
                               guid=trip["guid"], remaining=debit["quantity"], **result)
        return result

    async def commit_dream_effects(self, bridge: Bridge, trip: dict, *, present: bool) -> bool:
        if self.native_profile is None:
            raise RuntimeError("The Stardust effects require an isolated canonical host save")
        pawn = self.last_game.get("pawns", {}).get("local", {}).get("name")
        if self.resident_native_host:
            snapshot, proof = await native_resident_dream.effects(self, bridge, trip, present=present)
        else:
            native_zone_lease.renew(bridge)
            snapshot = await bridge.command("native-dream-effects", pawn, trip["kind"], trip["destination"],
                                            trip["tarot"] or "-", timeout=5)
            proof = snapshot.get("native_dream_effects", {})
        if (snapshot.get("state") != "hosting" or snapshot.get("map") != trip["source"] or proof.get("pawn") != pawn
                or any(proof.get(key) != trip[key] for key in ("source", "kind", "destination", "tarot"))
                or not -(2**31) <= proof.get("before", 0) < proof.get("after", 0) < 2**31):
            raise RuntimeError("The host's stock Stardust effects were not verified")
        # Save and flush while the game thread plays the authored pose.
        presentation_ends = time.monotonic() + proof.get("presentation_ms", 0) / 1000
        self.last_game = snapshot
        self.last_seen = time.monotonic()
        flushed = proof.get("stock_event") == "Player_Teleport" and self.world_flush_supported
        if flushed:
            await self.flush_native_world(bridge)
        candidate = native_dream.effects_applied(self.party)
        revision = await self.checkpoint_native(bridge, candidate)
        self.party = candidate
        self.control.event("native_dream_effects_committed", id=trip["id"], guid=trip["guid"], revision=revision, **proof)
        if present and (remaining := presentation_ends - time.monotonic()) > 0:
            await asyncio.sleep(remaining)
        return flushed

    async def advance_dream(self, bridge: Bridge, transport, *, wiped: bool = False,
                            requested: bool = False) -> dict | None:
        trip = native_dream.visit(self.party)
        if not trip or trip["phase"] == "departing" or not self.dream_isolated(self.last_game, destination=trip["destination"]):
            return
        if trip["destination"] == NOTHING and trip["phase"] == "visiting" and not (wiped or requested):
            overlap = self.last_game.get("native_nothing_return", {})
            local = self.last_game.get("pawns", {}).get("local", {}).get("name")
            if (self.nothing_overlap_visit != trip["id"] and local and overlap.get("map") == NOTHING
                    and overlap.get("pawn") == local and overlap.get("volume") == NOTHING_VOLUME):
                self.nothing_overlap_visit = trip["id"]
                requested = not self.party["players"]["host"]["downed"] and not self.party["wipe"]
                self.control.event("native_nothing_overlap", id=trip["id"], accepted=bool(requested), pawn=local)
        now = time.time()
        stone = self.last_game.get("native_black_stone", {})
        verified = self.resident_black_stone_checkpoint if self.resident_native_host else None
        stone_status = stone.get("status", "")
        if not verified and trip["destination"] == BLACK_OCEAN and (stone_status == "pickup_receipt_expired"
                or stone_status.startswith("stock_pickup_") and stone_status != "stock_pickup_pending"):
            if self.resident_native_host:
                self.native_checkpoint_unsafe = True
                return {"ok": False, "error": stone_status, "pending": True}
            self.native_checkpoint_unsafe = self.stopping = True
            raise RuntimeError(f"The stock Black Stone outcome could not be verified ({stone_status})")
        previously_collected = self.party.get("native_black_stone_pickup", {})
        picked_stone = bool(trip["destination"] == BLACK_OCEAN and stone.get("map") == BLACK_OCEAN
                            and stone.get("entry") in ("stock_f", "fixture") and native_gold.valid_guid(stone.get("guid"))
                            and stone.get("pawn") == self.last_game.get("pawns", {}).get("local", {}).get("name")
                            and previously_collected.get("visit_id") != trip["id"])
        if picked_stone and self.resident_native_host and verified is None:
            verified = BlackStoneCheckpoint(trip["id"], self.native_request_visit(), stone["guid"], stone["entry"], now)
            self.resident_black_stone_checkpoint = verified
        if verified or picked_stone or self.last_game["native_dream_isolation"]["early_requested"]:
            if verified and (verified.visit != trip["id"] or verified.scope != self.native_request_visit()):
                return {"ok": False, "error": "native_black_stone_checkpoint_scope_changed", "pending": True}
            candidate = native_dream.accelerate(self.party, verified.picked_at if verified else now)
            if verified or picked_stone:
                if candidate is self.party:
                    candidate = party.load_party(self.party)
                guid, entry = (verified.guid, verified.entry) if verified else (stone["guid"], stone["entry"])
                receipt = {"visit_id": trip["id"], "guid": guid, "entry": entry}
                candidate["native_black_stone_pickup"] = receipt
                self.native_checkpoint_unsafe = True
                revision = await self.checkpoint_native(bridge, candidate)
                self.party = candidate
                self.resident_black_stone_checkpoint = None
                self.native_checkpoint_unsafe = False
                self.control.event("native_black_stone_pickup_committed", revision=revision, **receipt)
                self.control.event("stardust_early_return_requested", id=trip["id"],
                                   deadline=native_dream.visit(candidate)["deadline"])
            elif candidate is not self.party:
                if not self.resident_native_host:
                    self.checkpoint(candidate)
                self.party = candidate
                self.control.event("stardust_early_return_requested", id=trip["id"], deadline=now)
        if not wiped and not requested and not native_dream.return_due(self.party, now):
            return
        roles = self.roles()
        destination = trip["return_map"]
        if (self.resident_native_host and destination != self.last_game.get("map")
                and destination not in AUTHORED_MAPS | EXPANDED_MAPS):
            if refusal := await self.qualify_discovered_destination(bridge, destination, roles):
                return refusal
        refusal = None if wiped or trip["phase"] == "returning" else self.travel_refusal(trip["return_map"], roles)
        if refusal:
            if refusal != self.dream_blockers:
                self.control.event("stardust_return_blocked", id=trip["id"], result=refusal)
                self.dream_blockers = refusal
            return refusal
        self.dream_blockers = None
        if (transport is not None and self.resident_native_host and not wiped and trip["phase"] != "returning"
                and not await self.settle_checkpoint_reports(bridge, transport, roles, kind="dream-return")):
            return {"ok": False, "error": "native_departure_reports_pending"}
        self.transitioning = True
        if self.resident_native_host:
            self._resident_travel_source = self.zone_epoch, self.last_game.get("map")
        try:
            if trip["phase"] != "returning":
                candidate = native_dream.returning(self.party)
                await self.checkpoint_native(bridge, candidate)
                self.party = candidate
                trip = native_dream.visit(self.party)
            result = await self.switch_zone(bridge, transport, trip["return_map"], "Bed", roles, dream_plan=trip)
            self.control.event("stardust_return_completed", id=trip["id"], guid=trip["guid"],
                               arrival=self.last_game.get("native_authored_arrival" if self.resident_native_host
                                                          else "native_blue_arrival"), **result)
            return result
        finally:
            if self.resident_native_host:
                self._resident_travel_source = None
            self.transitioning = False

    async def terminal_dream_return(self, bridge: Bridge, transport) -> dict:
        trip = native_dream.visit(self.party)
        if (not trip or trip["destination"] != NOTHING or trip["phase"] != "visiting"
                or not self.dream_isolated(self.last_game, destination=NOTHING)
                or self.transitioning or self.stopping or self.native_checkpoint_unsafe or self.party["wipe"]
                or self.party["players"]["host"]["downed"]):
            return {"ok": False, "error": "terminal_dream_return_unavailable"}
        return await self.advance_dream(bridge, transport, requested=True)

    def authenticated_guest(self, guest_id: str) -> tuple[str, str] | None:
        if self.guest and self.guest["guest_id"] == guest_id and self.guest["disconnected"] is None:
            return "guest", self.guest["character_id"]
        return None

    def guest_world_start_frame(self, epoch: object) -> dict | None:
        game = self.last_game
        area = game.get("map")
        if (not self.native_zones or self.transitioning or self.native_checkpoint_unsafe
                or time.monotonic() - self.last_seen > 1.5 or game.get("state") != "hosting"
                or game.get("server_connection") is not False or epoch != self.zone_epoch
                or not isinstance(area, str) or area not in self.allowed_maps or area in PLAYTEST_MAPS):
            return None
        scene = game.get("native_scene")
        if not isinstance(scene, dict) or scene.get("active_map") != area:
            return None
        seed, seconds = scene.get("instance_seed"), scene.get("game_seconds")
        if (type(seed) not in (float, int) or not -2147483648 <= seed <= 2147483647 or int(seed) != seed
                or type(seconds) not in (float, int) or not 0 < seconds <= native_guest_clock.MAX_MILLISECONDS / 1000):
            return None
        milliseconds = round(seconds * 1000)
        if not 0 < milliseconds <= native_guest_clock.MAX_MILLISECONDS:
            return None
        start = {"session": self.control.generation, "epoch": epoch, "map": area,
                 "seed": int(seed), "milliseconds": milliseconds}
        key = native_guest_clock.STATIC_WORLD_SEED
        static = game.get(key)
        if (isinstance(static, dict) and static.get("map") == area
                and "value" in static and native_guest_clock.valid_static_seed(static["value"])):
            start[key] = static["value"]
        return start

    def snapshot_for_guest(self, guest_id: str, role: str, world_start_only: bool = False) -> dict:
        if (source := getattr(self, "_resident_travel_source", None)) and self.last_game.get("map") != source[1]:
            # Destination gameplay cannot use the old epoch while its checkpoint is pending.
            reply = {"ok": True, "zone_epoch": source[0], "viewer_role": role,
                     "zone": source[1], "travel_in_progress": True}
            if not world_start_only:
                reply["gameplay"] = {}
            return reply
        reply = {"ok": True, "zone_epoch": self.zone_epoch, "viewer_role": role,
                 "zone": self.last_game["map"], "travel_in_progress": self.transitioning}
        if self.transitioning and (destination := getattr(self, "loading_zone", None)) and destination != reply["zone"]:
            reply["loading_zone"] = destination
        if source := getattr(self, "zone_fade_from", None):
            reply["zone_fade_from"] = source
        # Startup only needs visit metadata and its clock receipt. Normal snapshots establish the gameplay baseline.
        if world_start_only:
            return reply
        roles = self.roles()
        character = roles.get(role, "")
        roster = self._public_roster()
        gameplay = self.public_gameplay(viewer=character, roster=roster)
        if self.resident_native_host and (recovery := self.resident_party.frame(self)) is not None:
            gameplay[native_resident_party.FRAME] = recovery
        if self.resident_native_host and (placed := self.resident_placed_pickups.frame(self)) is not None:
            gameplay[native_resident_placed_pickup.FRAME] = placed
        gameplay[native_loot.ROLL_REVISION] = self.crate_publication.observe(
            gameplay.get(native_loot.STATE_KEY, {}), (self.last_game.get("map"), self.zone_epoch))
        if self.native_guest and self.prop_carry_bridge is not None:
            gameplay[native_prop_carry.RELEASE_POSE] = True
        if (isinstance(self.relay, link.HostLink) and self.prop_carry_bridge is not None
                and self.prop_carry_bridge.local_bridge is not None):
            gameplay[native_prop_carry.POSE_DATAGRAM] = True
        if self.last_game.get(native_inventory.SPLIT_CAPABILITY) == 1:
            gameplay[native_inventory.SPLIT_CAPABILITY] = 1
            gameplay[native_inventory.SPLIT_PREVIEW_CAPABILITY] = 1
        if self.last_game.get(native_inventory.TAKE_AMMO_PREVIEW_CAPABILITY) == 1:
            gameplay[native_inventory.TAKE_AMMO_PREVIEW_CAPABILITY] = 1
        if self.last_game.get(native_inventory.SORT_CAPABILITY) == 1:
            gameplay[native_inventory.SORT_CAPABILITY] = 1
        if self.last_game.get(native_inventory.STORE_CAPABILITY) == 1:
            gameplay[native_inventory.STORE_CAPABILITY] = 1
        if self.last_game.get(native_inventory.UNEQUIP_CAPABILITY) == 1:
            gameplay[native_inventory.UNEQUIP_CAPABILITY] = 1
        if self.last_game.get(native_inventory.UNEQUIP_WORN_CAPABILITY) == 1:
            gameplay[native_inventory.UNEQUIP_WORN_CAPABILITY] = 1
        if self.last_game.get(native_resident_wipe.CAPABILITY) and (draft := self.resident_wipe.view(self, character)):
            gameplay[native_resident_wipe.FRAME] = draft
        if self.native_guest and self.native_profile and "shared_wallet" in gameplay:
            gameplay[native_wallet.ACK] = self.guest_wallet_receipts.get(character, [])
        if self.prop_carry_bridge is not None and native_prop_carry.HELD in self.last_game:
            if confirmation := self.prop_carry.grip_confirmation(character):
                gameplay[native_prop_carry.FILTER] = confirmation
        if "native_pawns" in gameplay and not self.resident_native_host:
            positions = self.authoritative_pawns(roles) if not self.transitioning and self.last_game.get("state") == "hosting" else {}
            gameplay[native_downed_markers.KEY] = native_downed_markers.frame(
                gameplay, positions, self.last_game["map"], self.zone_epoch, character)
        current_world = not self.transitioning and time.monotonic() - self.last_seen < 2
        if self.resident_native_host and current_world and self.last_game.get("state") == "hosting":
            if (walls := self.last_game.get(native_exit_walls.KEY)) is not None:
                gameplay[native_exit_walls.KEY] = {"map": self.last_game["map"], "epoch": self.zone_epoch, "shapes": walls}
        recipients = roster[1] if self.native_guest else {}
        member = recipients.get(character)
        if (character and current_world and self.last_game.get("state") == "hosting"
                and (cues := self.last_game.get(native_anomaly_effects.KEY))):
            origins = self.last_game.get(native_anomaly_effects.CUE_ORIGINS)
            if member and origins:
                cues = [cue for cue in cues if origins.get(cue[0]) != member["pawn"]]
            if cues:
                gameplay[native_anomaly_effects.KEY] = {
                    "map": self.last_game["map"], "epoch": self.zone_epoch, "cues": cues,
                }
        if member and member["connected"] and current_world:
            pawn = member["pawn"]
            if reputation := native_stock_reputation.host_frame(self):
                gameplay[native_stock_reputation.FRAME] = reputation
            if self.resident_native_host and (quest_xp := self.resident_quest_rewards.frame(self, character)):
                gameplay[native_rewards.FRAME] = quest_xp
            if self.resident_native_host and (package := self.resident_package_handoff.frame(self, character, pawn)):
                gameplay[native_package_handoff_journal.FRAME] = package
            if self.resident_native_host and (board_inventory := self.board_inventory.frame(self, character, pawn)):
                gameplay[native_board_contract.INVENTORY_KEY] = board_inventory
            if self.resident_native_host and self.last_game.get("state") == "hosting":
                if looks := self.avatar_looks.frame(self, character, recipients=recipients):
                    gameplay[resident_avatar.FRAME] = looks
                if self.avatar_looks.needs_guest_look(self, character, member):
                    reply[resident_avatar.ACK] = resident_avatar.REQUEST_LOOK
            if self.resident_native_host and (display := party_hud.frame(self, character, recipients=recipients)):
                gameplay[party_hud.KEY] = display
            if revision := self.guest_pickup_revisions.get(character):
                gameplay[native_inventory_grant.PICKUP_REVISION] = revision
            gameplay[native_flashlight.GUEST_SUPPORT] = True
            if beams := native_flashlight.peer_frame(self, exclude=character, recipients=recipients):
                gameplay[native_flashlight.GUEST_BEAMS] = beams
            if health := native_guest_ui.health_frame(
                self.last_game, self.zone_epoch, character, member, gameplay["players"].get(role, {})
            ):
                if self.resident_native_host:
                    health["sequence"] = self.last_game.get("sequence", 0)
                gameplay[native_guest_ui.HEALTH] = health
            self.voice_audio.observed(self.last_game, self.zone_epoch, resident=self.resident_native_host)
            if voice_frame := self.voice_audio.frame(self.last_game, self.zone_epoch, pawn):
                gameplay[native_voice.KEY] = voice_frame
            hurt_scope = character.replace("-", "") if self.resident_native_host else None
            if hurt_frame := native_damage_feedback.frame(self.last_game, self.zone_epoch, pawn, save_scope=hurt_scope):
                gameplay[native_damage_feedback.KEY] = hurt_frame
            if ground_fire := native_drum_fire.host_frame(self.last_game, self.zone_epoch):
                gameplay[native_drum_fire.KEY] = ground_fire
            if mobile := self.last_game.get(native_anomaly_effects.MOBILE_CANISTERS):
                gameplay[native_anomaly_effects.MOBILE_CANISTERS] = {
                    "map": self.last_game["map"], "epoch": self.zone_epoch, "actors": mobile,
                }
            if self.resident_native_host and (roster := self.last_game.get(native_anomaly_effects.ELECTRODE_ROSTER)):
                gameplay[native_anomaly_effects.ELECTRODE_ROSTER] = {
                    "map": self.last_game["map"], "epoch": self.zone_epoch, "actors": roster,
                }
            sensors = [[row["path"], row["relative"]] for row in self.last_game.get(native_anomaly_effects.VORTEX_SENSORS, [])
                       if row["path"]]
            if sensors:
                gameplay[native_anomaly_effects.VORTEX_SENSORS] = {
                    "map": self.last_game["map"], "epoch": self.zone_epoch, "sensors": sensors,
                }
            electrodes = self.last_game.get(native_anomaly_effects.ELECTRODE_PHASES)
            if electrodes:
                gameplay[native_anomaly_effects.ELECTRODE_PHASES] = {
                    "map": self.last_game["map"], "epoch": self.zone_epoch,
                    "electrodes": [[row["path"], row["location"], row["phase"]] for row in electrodes],
                }
            if angler_lights := native_anomaly_effects.angler_frame(self.last_game, self.zone_epoch, pawn):
                gameplay[native_anomaly_effects.ANGLER_COLORS] = angler_lights
            if observer_opacity := native_anomaly_effects.observer_frame(self.last_game, self.zone_epoch, pawn):
                gameplay[native_anomaly_effects.OBSERVER_OPACITY] = observer_opacity
            props = {path: row["phase"] for path, row in self.last_game.get(native_anomaly_effects.CANISTERS, {}).items()
                     if row["changed"]}
            if props:
                gameplay[native_anomaly_effects.CANISTERS] = {
                    "map": self.last_game["map"], "epoch": self.zone_epoch, "props": props,
                }
            fixed = (self.fixed_explosive_roster.snapshot(self.last_game, self.zone_epoch) if self.resident_native_host
                     else native_anomaly_effects.fixed_explosive_frame(
                         self.last_game.get(native_anomaly_effects.FIXED_EXPLOSIVES, {}), self.last_game["map"], self.zone_epoch))
            if fixed is not None:
                gameplay[native_anomaly_effects.FIXED_EXPLOSIVES] = fixed
            breakables = (self.destructible_roster.observe(self.last_game, self.zone_epoch) if self.resident_native_host
                          else self.last_game.get(native_destructibles.KEY))
            if breakables is not None:
                gameplay[native_destructibles.KEY] = {
                    "map": self.last_game["map"], "epoch": self.zone_epoch, "actors": breakables,
                }
                if self.resident_native_host and self.destructible_roster.retired:
                    gameplay[native_destructibles.KEY]["retired"] = self.destructible_roster.retired
                if self.resident_native_host and (overflow := self.destructible_roster.overflow):
                    gameplay[native_destructibles.OVERFLOW_KEY] = {
                        "map": self.last_game["map"], "epoch": self.zone_epoch, "actors": overflow,
                    }
            if (acid_pools := self.last_game.get(native_anomaly_effects.ACID_POOLS)) is not None:
                gameplay[native_anomaly_effects.ACID_POOLS] = {
                    "map": self.last_game["map"], "epoch": self.zone_epoch, "actors": acid_pools,
                }
            equipped = self.last_game.get("native_guest_equipped_weapons", {}).get(pawn, {})
            kind = equipped.get("kind")
            if native_gold.valid_guid(equipped.get("guid")) and kind in native_guest_weapon.FIRE_CLASSES:
                gameplay["native_equipped_weapon"] = dict(equipped, pawn=pawn, map=self.last_game["map"])
            if native_gold.valid_guid(equipped.get("guid")) and kind in native_loot.PRY_TOOL_ACTIONS and self.native_loot_input:
                gameplay["native_equipped_weapon"] = dict(equipped, pawn=pawn, map=self.last_game["map"])
            if self.native_guest_controls and native_guest_melee.is_equipped(equipped, self.last_game["map"], equipped.get("guid")):
                gameplay["native_equipped_weapon"] = dict(equipped, pawn=pawn, map=self.last_game["map"])
            if (self.native_guest_controls and self.native_host_dig_live and kind == native_host_dig_live.GUEST_KIND
                    and native_gold.valid_guid(equipped.get("guid"))):
                gameplay["native_equipped_weapon"] = dict(equipped, pawn=pawn, map=self.last_game["map"])
            if (native_gold.valid_guid(equipped.get("guid")) and kind == "camera" and self.last_game["map"] == DEAD_BRIDGE
                    and self.party.get("native_quests", {}).get(native_turret_photo.QUEST_ID, {}).get("step") in (1, 2)):
                gameplay["native_equipped_weapon"] = dict(equipped, pawn=pawn, map=DEAD_BRIDGE, quest=native_turret_photo.QUEST_ID)
            elif (native_gold.valid_guid(equipped.get("guid")) and kind == "camera"
                  and self.last_game.get(native_turret_photo.STOCK_READY) == self.last_game["map"]):
                gameplay["native_equipped_weapon"] = dict(equipped, pawn=pawn, map=self.last_game["map"],
                                                         quest=native_turret_photo.STOCK_SCOPE)
        reply["gameplay"] = gameplay
        power = gameplay.get(native_stock_switch.KEY, {})
        if any(native_stock_switch.MEDIA_ORIGIN in row for row in power.get("switches", {}).values()):
            reply[native_stock_switch.MEDIA_CLOCK] = time.time_ns() // 1_000_000
        if self.map_preflight and (challenge := self.map_preflight.offer(character)):
            reply[native_map_preflight.CHALLENGE] = challenge
        departure = self.departure_reports
        if departure and not departure.interrupted and departure.epoch == self.zone_epoch and character in departure.pending:
            reply[_DEPARTURE_OFFER] = departure.nonce
        return reply

    def scoped_guest_sprints(self, reports, members, leases):
        active = {}
        for character, report in reports.items():
            epoch, lease, pawn, _, _ = report
            member = members.get(character)
            if (epoch == self.zone_epoch and lease == leases.get(character)
                    and member and member["connected"] and member["pawn"] == pawn):
                active[character] = report
        return active

    def report_guest_motion_sprint(self, mailbox, character, lease, pawn, sprinting, now):
        # The pose receiver has checked this packet's admitted owner, visit, and sequence.
        state = (self.zone_epoch, lease, pawn, sprinting)
        previous = self.guest_motion_sprints.get(character)
        self.guest_motion_sprints[character] = (*state, now + _GUEST_MOTION_SPRINT_AGE)
        if previous is None or previous[:4] != state or previous[4] <= now:
            self.project_resident_guest_sprints(mailbox, now)

    def project_resident_guest_sprints(self, mailbox, now):
        if not (self.guest_sprints or self.guest_motion_sprints or self.applied_guest_sprints):
            return
        game = self.last_game
        area, scope = game.get("map"), game.get("save_scope")
        pawn = game.get("pawns", {}).get("local", {}).get("name")
        if (mailbox is None or self.transitioning or self.stopping or game.get("state") != "hosting"
                or not area or not pawn or not native_guest_drop_record.valid_id(scope)):
            return

        members, leases = self.native_recipients(), self.guest_lease_ids()
        self.guest_sprints = self.scoped_guest_sprints(self.guest_sprints, members, leases)
        self.guest_sprints = {character: report for character, report in self.guest_sprints.items()
                              if report[4] > now}
        self.guest_motion_sprints = self.scoped_guest_sprints(self.guest_motion_sprints, members, leases)
        active = self.guest_sprints.copy()
        for character, report in self.guest_motion_sprints.items():
            expires = report[4]
            if expires > now:
                active[character] = report
            elif character in active and active[character][4] <= expires + _GUEST_SPRINT_REPORT_AGE:
                # After the motion lease expires, require a fresh reliable report.
                active.pop(character)

        states = tuple(sorted((character, report[2], "1" if report[3] else "0")
                              for character, report in active.items()))
        receipt = (self.zone_epoch, scope, area, pawn, states)
        if receipt != self.applied_guest_sprints:
            arguments = tuple(value for state in states for value in state)
            if mailbox.publish_guest_sprints((scope, area, pawn, *arguments)):
                self.applied_guest_sprints = receipt

    async def project_guest_sprints(self, bridge):
        now = time.monotonic()
        if self.resident_native_host:
            self.project_resident_guest_sprints(bridge.local_bridge, now)
            return
        if not self.guest_sprints and self.applied_guest_sprints is None:
            return
        area = self.last_game.get("map")
        if not area or self.last_game.get("state") != "hosting":
            return
        reports = self.scoped_guest_sprints(self.guest_sprints, self.native_recipients(), self.guest_lease_ids())
        self.guest_sprints = {character: report for character, report in reports.items() if report[4] > now}
        states = tuple(sorted((report[2], "1" if report[3] else "0") for report in self.guest_sprints.values()))
        receipt = (self.zone_epoch, states)
        if receipt != self.applied_guest_sprints:
            arguments = tuple(value for state in states for value in state)
            view = await bridge.command(native_player_avatar.GUEST_SPRINTS, area, *arguments, timeout=2)
            if ((self.zone_epoch, self.last_game.get("map")) != (receipt[0], area)
                    or self.last_game.get("state") != "hosting"):
                return
            if view.get(native_player_avatar.HOST_CONTROL_REPLY):
                pawn = self.last_game.get("pawns", {}).get("local", {}).get("name")
                if view["pawn"] != pawn or view["sequence"] < self.last_game.get("sequence", 0):
                    raise RuntimeError("The resident guest sprint receipt did not match the current host")
            self.applied_guest_sprints = receipt

    def receive_prop_pose(self, guest_id: str, frame: bytes) -> None:
        bridge, identity = self.prop_carry_bridge, self.authenticated_guest(guest_id)
        if bridge is None or bridge.local_bridge is None or identity is None or self.guest_leave_pending(guest_id):
            return
        with contextlib.suppress(OSError, RuntimeError, ValueError):
            self.prop_carry.apply_pose(bridge, identity[1], *native_prop_carry.unpack_pose(frame))

    def receive_drop_pose(self, guest_id: str, frame: bytes) -> None:
        identity = self.authenticated_guest(guest_id)
        if self.resident_native_host and identity is not None and not self.guest_leave_pending(guest_id):
            with contextlib.suppress(ValueError):
                self.resident_drops.move(self, identity[1], *resident_drops.unpack_pose(frame))

    def guest_request(self, guest_id: str, request: dict):
        """Derive character identity from the authenticated link, never the payload."""
        if self.stopping:
            reason = "native_checkpoint_unsafe" if self.native_checkpoint_unsafe else "host_stopping"
            return {"ok": False, "error": reason}
        if request == {"action": "characters"}:
            return self.store.linked_character_catalog_reply(guest_id)
        if request.get("action") == "create-character" and set(request) in (
                {"action", "name", "operation_id"}, {"action", "name", "operation_id", "appearance"},
                {"action", "name", "operation_id", "appearance", "profile"}):
            return self.create_guest_character(guest_id, request)
        identity = self.authenticated_guest(guest_id)
        if not identity:
            return {"ok": False, "error": "guest_not_active"}
        role, character = identity
        if request.get("action") == "snapshot" and request.keys() <= {
            "action", native_voice.REPORT, "avatar_aim", "sprinting", "zone_epoch", native_guest_clock.WORLD_START,
            resident_avatar.REPORT,
            native_package_handoff_journal.ACK,
            native_board_contract.INVENTORY_ACK,
            native_flashlight.GUEST_SOURCE, native_player_avatar.GUEST_LIGHTER, native_player_avatar.GUEST_VISOR,
            gameplay_snapshot.BASE, gameplay_snapshot.ROW_UPDATES, gameplay_snapshot.WORLD_UPDATES,
            gameplay_snapshot.PLACEMENT_UPDATES, gameplay_snapshot.DROP_UPDATES, gameplay_snapshot.FIELD_UPDATES,
            native_map_preflight.VOTE, _DEPARTURE_READY,
        }:
            departure = self.departure_reports
            if (departure and not departure.interrupted and departure.epoch == self.zone_epoch == request.get("zone_epoch")
                    and request.get(_DEPARTURE_READY) == departure.nonce and character in departure.pending):
                departure.pending.remove(character)
                self.native_request_ready.set()
            if self.map_preflight:
                self.map_preflight.receive(character, request.get("zone_epoch"), request.get(native_map_preflight.VOTE))
            look_ack = None
            voice_ack = None
            if request.get("zone_epoch") == self.zone_epoch and not self.transitioning:
                member = self.native_recipients().get(character) if self.native_guest else None
                if member and member["connected"] and time.monotonic() - self.last_seen < 2:
                    if native_voice.REPORT in request:
                        self.voice_audio.observed(self.last_game, self.zone_epoch, resident=self.resident_native_host)
                        voice_ack = self.voice_audio.received(
                            self.last_game, self.zone_epoch, member["pawn"], request[native_voice.REPORT])
                    if self.resident_native_host and resident_avatar.REPORT in request:
                        look_ack = self.avatar_looks.receive(self, character, request[resident_avatar.REPORT])
                    if self.resident_native_host and native_package_handoff_journal.ACK in request:
                        self.resident_package_handoff.acknowledge(self, character, member["pawn"],
                                                                 request[native_package_handoff_journal.ACK])
                    if self.resident_native_host and native_board_contract.INVENTORY_ACK in request:
                        self.board_inventory.acknowledge(self, character, member["pawn"],
                                                         request[native_board_contract.INVENTORY_ACK])
                    if type(request.get("avatar_aim")) is bool:
                        native_player_avatar.guest_aim(self, character, member, request["avatar_aim"])
                    if native_player_avatar.GUEST_LIGHTER in request:
                        native_player_avatar.guest_lighter(self, character, member, request[native_player_avatar.GUEST_LIGHTER])
                    if native_player_avatar.GUEST_VISOR in request:
                        native_player_avatar.guest_visor(self, character, member, request[native_player_avatar.GUEST_VISOR])
                    if native_flashlight.GUEST_SOURCE in request:
                        native_flashlight.receive_guest(self, character, member["pawn"], request[native_flashlight.GUEST_SOURCE])
                    if type(request.get("sprinting")) is bool and (lease := self.guest_lease_ids().get(character)):
                        prior = self.guest_sprints.get(character)
                        state = (self.zone_epoch, lease, member["pawn"], request["sprinting"])
                        self.guest_sprints[character] = (*state, time.monotonic() + _GUEST_SPRINT_REPORT_AGE)
                        if self.resident_native_host and (prior is None or prior[:4] != state):
                            self.native_request_ready.set()
            world_start = request.get(native_guest_clock.WORLD_START) is True
            world_start_only = world_start and request.keys() == {"action", "zone_epoch", native_guest_clock.WORLD_START}
            reply = self.snapshot_for_guest(guest_id, role, world_start_only)
            if look_ack is not None:
                reply[resident_avatar.ACK] = look_ack
            if voice_ack is not None:
                reply[native_voice.ACK] = voice_ack
            if (world_start and reply.get("travel_in_progress") is False
                    and (start := self.guest_world_start_frame(request.get("zone_epoch"))) is not None):
                reply[native_guest_clock.WORLD_START] = start
            if "gameplay" not in reply or world_start:
                return reply
            return self.gameplay_snapshots.encode(
                guest_id, character, request.get(gameplay_snapshot.BASE), reply,
                row_updates=request.get(gameplay_snapshot.ROW_UPDATES) is True,
                world_updates=request.get(gameplay_snapshot.WORLD_UPDATES) is True,
                placement_updates=request.get(gameplay_snapshot.PLACEMENT_UPDATES) is True,
                drop_updates=request.get(gameplay_snapshot.DROP_UPDATES) is True,
                field_updates=request.get(gameplay_snapshot.FIELD_UPDATES),
            )
        action = request.get("action")
        if action in (link.GUEST_LEAVE, link.GUEST_LEAVE_CONFIRM):
            operation, epoch = request.get("operation_id"), request.get("target")
            if (set(request) != {"action", "operation_id", "target"} or not isinstance(operation, str)
                    or not party.REQUEST_ID.fullmatch(operation) or epoch != self.zone_epoch):
                return {"ok": False, "error": "native_session_leave_invalid"}
            return self.enqueue_native_request(guest_id, request)
        if self.guest_leave_pending(guest_id):
            return {"ok": False, "error": "native_session_leave_pending"}
        if action in _WIPE_TRAVEL_ACTIONS:
            if (not self.last_game.get(native_resident_wipe.CAPABILITY)
                    or set(request) != {"action", "operation_id", "target"}):
                return {"ok": False, "error": "native_wipe_scope_unavailable"}
            try:
                return {"ok": True, **self.resident_wipe.action(
                    self, character, action, request["operation_id"], request["target"])}
            except party.RuleError as error:
                reason = str(error)
                self.control.event("native_resident_wipe_refused", retain_fault=True, action=action, character_id=character, reason=reason)
                return {"ok": False, "error": reason}
        # Admit shared actions against the visit where the guest sent them.
        # Keep the operation payload unchanged for existing receipts and handlers.
        if request.get("zone_epoch") != self.zone_epoch:
            return {"ok": False, "error": "game_snapshot_unavailable"}
        request = {key: value for key, value in request.items() if key != "zone_epoch"}
        if self.resident_native_host and action == native_board_contract.INVENTORY_PAGE:
            if set(request) != {"action", "operation_id", "target"}:
                return {"ok": False, "error": "native_board_inventory_invalid_request"}
            try:
                page = self.board_inventory.page(self, guest_id, character, request["operation_id"], request["target"])
                return {"ok": True, native_board_contract.INVENTORY_KEY: page}
            except ValueError as error:
                return {"ok": False, "error": str(error)}
        if self.resident_native_host and action == native_resident_party.REVIVE:
            if set(request) != {"action", "operation_id", "target"}:
                return {"ok": False, "error": "native_resident_party_invalid_request"}
            requested = request["target"]
            target = requested.split("@") if isinstance(requested, str) else ()
            if len(target) != 3:
                return {"ok": False, "error": "native_resident_party_invalid_request"}
            try:
                return {"ok": True, **self.resident_party.revive(self, character, request["operation_id"], *target)}
            except party.RuleError as error:
                return {"ok": False, "error": str(error)}
        if self.resident_native_host and action == resident_drops.MOTION:
            if set(request) != {"action", "operation_id", "target"}:
                return {"ok": False, "error": "native_drop_invalid_motion"}
            try:
                if isinstance(request["target"], str) and request["target"].startswith("gone@"):
                    retired = resident_drops.decode_retirement(request["target"])
                    return {"ok": self.resident_drops.retire_original(self, character, *retired)}
                pose = resident_drops.decode_reliable_pose(request["target"])
            except ValueError:
                return {"ok": False, "error": "native_drop_invalid_motion"}
            return {"ok": self.resident_drops.move(self, character, *pose)}
        if self.resident_native_host and action not in (
            native_guest_inventory.ACTION, native_stock_door.ACTION, native_ladder.ACTION,
            native_crate_outcome.REPORT, native_loot.CLAIM, native_loot.PROJECTION_PERMISSION,
            native_loot.LOCKPICK,
            native_resident_placed_pickup.ACTION, *resident_drops.ACTIONS,
            native_inventory_layout.ACTION, native_resident_consumable.ACTION, native_resident_passives.ACTION,
            native_sealed_package.ACTION,
            native_guest_consumable.COOKED_MEAL,
            native_stock_quest_journal.PHOTO, native_stock_quest_journal.DIALOGUE,
            native_stock_quest_journal.DIALOGUE_TURNIN,
            native_flare.RESIDENT, *native_resident_combat.ACTIONS,
            native_guest_weapon.SELECT_EQUIPMENT, native_guest_weapon.RELOAD, native_stock_switch.REPORT,
            native_board_contract.CATALOG, "native-quest-start", "native-quest-turnin", *native_finite_shop.ACTIONS,
            native_trade_screen.PRESENCE, native_inventory.TAKE_AMMO, native_wallet.REPORT, *native_resident_barter.ACTIONS, native_resident_sewer.ACTION,
            native_broker.RESIDENT_INTERACT, native_broker.RESIDENT_ACCEPT,
            native_prop_carry.ACTION, native_prop_carry.AIM, native_resident_bags.RECOVER, native_resident_bags.PAGE,
            native_mindcore_carry.ACTION,
            native_resident_scientist.ACTION,
            native_mindcore.PREFLIGHT, native_mindcore.UPLOAD, *native_mosby_tape.PREFLIGHTS, *native_mosby_tape.CONVERSIONS,
        ):
            return {"ok": False, "error": "native_host_action_unavailable"}
        if self.resident_native_host and action in ("native-quest-start", "native-quest-turnin"):
            try:
                visit, _, _ = native_board_contract.menu_selection(request.get("target"))
                native_board_contract.require_visit(self, visit)
            except party.RuleError as error:
                return {"ok": False, "error": str(error)}
        if action == native_prop_carry.AIM and self.prop_carry_bridge and set(request) == {"action", "operation_id", "target"}:
            try:
                return self.prop_carry.aim(self.prop_carry_bridge, character, request["target"])
            except (OSError, ValueError, RuntimeError) as error:
                return {"ok": False, "error": str(error)}
        if action == native_mindcore_carry.ACTION and self.mindcore_carry:
            try:
                if set(request) != {"action", "operation_id", "target"} or not native_mindcore_carry.token(request.get("operation_id")):
                    raise ValueError("Invalid Core carry operation")
                carry = native_mindcore_carry.Request.parse(request["target"])
            except ValueError as error:
                return {"ok": False, "error": str(error)}
            if carry.edge == "aim":
                return self.mindcore_carry.aim(character, carry)
            if carry.edge == "drop":
                return self.mindcore_carry.release_authenticated(character, carry)
            return self.enqueue_native_request(guest_id, request)
        if (self.resident_native_host and action == native_resident_scientist.ACTION
                and set(request) == {"action", "operation_id", "target"}):
            return self.enqueue_native_request(guest_id, request)
        if (action in (native_smg_hold.ACTION, native_smg_hold.AIM_ACTION)
                and self.smg_holds and set(request) == {"action", "operation_id", "target"}):
            operation = request.get("operation_id")
            if not isinstance(operation, str) or not party.REQUEST_ID.fullmatch(operation):
                return {"ok": False, "error": "invalid_operation_id"}
            handler = self.smg_holds.aim if action == native_smg_hold.AIM_ACTION else self.smg_holds.authenticated
            return handler(guest_id, request["target"])
        action_fields = {"action", "operation_id", "target"}
        fields = set(request)
        if (self.resident_native_host and action in native_resident_barter.ACTIONS and self.native_shop_view
                and fields == action_fields
                and (continuation := native_resident_barter.response_continuation(request["target"]))):
            # Cached chunks are immutable and need no gameplay command or queue slot.
            transport_current = link.host_action_current.get()
            if character not in self.guest_lease_ids() or (transport_current is not None and not transport_current()):
                return {"ok": False, "error": "guest_not_active"}
            try:
                return {"ok": True, **self.resident_barter.read_chunk(
                    self, guest_id, character, action, request["operation_id"], continuation)}
            except party.RuleError as error:
                return {"ok": False, "error": str(error)}
        stock_screen = self.resident_native_host and native_trade_screen.valid_sequence(request.get("screen"))
        if action in GUEST_NATIVE_ACTIONS and (
                fields == action_fields
                or action in native_finite_shop.ACTIONS
                and (fields == action_fields | {"merchant"} or stock_screen and fields == action_fields | {"merchant", "screen"})
                and (request["merchant"] == native_finite_shop.CASTAWAY_ACTOR or self.resident_native_host
                     and native_finite_shop.stock_merchant(self.last_game.get("map"), request["merchant"]))
                or action in native_resident_barter.ACTIONS and stock_screen and fields == action_fields | {"screen"}):
            return self.enqueue_native_request(guest_id, request)
        if action not in ("interact", "buy", "keep") or set(request) - {"action", "operation_id", "target", "retained"}:
            return {"ok": False, "error": "action_unavailable"}
        return self.guest_party_action(guest_id, character, self.zone_epoch, request)

    async def create_guest_character(self, guest_id: str, request: dict) -> dict:
        await self.store.wait_for_checkpoint()
        if self.stopping:
            return {"ok": False, "error": "host_stopping"}
        if self.resident_native_host and ("appearance" in request) != ("profile" in request):
            return {"ok": False, "error": "native_host_incomplete_guest_profile"}
        try:
            created = await self.store.create_linked_character_async(
                guest_id, request["name"], request["operation_id"],
                appearance=request.get("appearance"), profile=request.get("profile"),
            )
        except CampaignError as error:
            return {"ok": False, "error": str(error)}
        except OSError as error:
            with contextlib.suppress(OSError):
                self.control.event("guest_character_save_unavailable", reason=str(error)[:256])
            return {"ok": False, "error": "campaign_write_unavailable"}
        return {**self.store.linked_character_catalog_reply(guest_id), "character": created}

    async def guest_party_action(self, guest_id: str, character: str, epoch: str, request: dict) -> dict:
        await self.store.wait_for_checkpoint()
        identity = self.authenticated_guest(guest_id)
        if not identity or identity[1] != character:
            return {"ok": False, "error": "guest_not_active"}
        if epoch != self.zone_epoch:
            return {"ok": False, "error": "game_snapshot_unavailable"}
        if self.guest_leave_pending(guest_id):
            return {"ok": False, "error": "native_session_leave_pending"}
        action = request["action"]
        try:
            result = self.act(character, request.get("operation_id"),
                              action, request.get("target"), retained=request.get("retained"))
        except party.RuleError as error:
            if action == "interact" and request.get("target") is None and str(error) == "no_interaction_in_range":
                bag = native_inventory_death.nearby_bag(self, character)
                if bag:
                    return await self.enqueue_native_request(guest_id, {"action": "native-wipe-recover", "target": bag,
                                                                  "operation_id": request.get("operation_id")})
            return {"ok": False, "error": str(error)}
        return {"ok": True, **result}

    def native_request_visit(self) -> tuple[str, str | None, str | None, str | None]:
        game = self.last_game
        return (self.zone_epoch, game.get("map"), game.get("save_scope"),
                game.get("pawns", {}).get("local", {}).get("name"))

    def refuse_pending_native_requests(self) -> None:
        while not self.native_requests.empty():
            try:
                entry = self.native_requests.get_nowait()
            except asyncio.QueueEmpty:
                break
            if not entry.response.done():
                entry.response.set_result({"ok": False, "error": "game_snapshot_unavailable"})
        self.native_request_ready.clear()

    async def enqueue_native_request(self, guest_id: str, request: dict) -> dict:
        if self.stopping:
            return {"ok": False, "error": "game_snapshot_unavailable"}
        identity = self.authenticated_guest(guest_id)
        transport_current = link.host_action_current.get()
        lease = self.guest_lease_ids().get(identity[1]) if identity else None
        if identity is None or lease is None or transport_current is not None and not transport_current():
            return {"ok": False, "error": "guest_not_active"}
        future = asyncio.get_running_loop().create_future()
        entry = NativeGuestRequest(guest_id, request, future, identity, lease, self.native_request_visit(),
                                   transport_current)
        timing = interaction_timing.active.get()
        category = _INTERACTION_CATEGORIES.get(request["action"]) if timing else None
        try:
            self.native_requests.put_nowait(entry)
        except asyncio.QueueFull:
            if category:
                timing.host_busy(category)
            return {"ok": False, "error": "native_actions_busy"}
        if category:
            timing.host_admitted(future, category)
        accepted = None
        try:
            if request["action"] in _TIMED_INTERACTIONS:
                self.control.event("host_interaction_queued", action=request["action"], operation_id=request["operation_id"])
            self.native_request_ready.set()
            reply = await future
            accepted = reply.get("ok") is True
            return reply
        finally:
            if category:
                timing.host_returned(future, accepted)

    def native_request_peers(self) -> Iterable[str]:
        return ()

    def guest_leave_pending(self, guest_id: str) -> bool:
        prior = self.prepared_guest_leaves.get(guest_id)
        return bool(guest_id in self.confirmed_guest_leaves or prior and prior.epoch == self.zone_epoch
                    and prior.expires > time.monotonic())

    @property
    def resident_native_host(self) -> bool:
        return self.last_game.get(NATIVE_RESIDENT_HOST_STATUS) is True

    @property
    def native_checkpoint_unsafe(self) -> bool:
        return self._native_checkpoint_unsafe

    @native_checkpoint_unsafe.setter
    def native_checkpoint_unsafe(self, unsafe: bool) -> None:
        scope = guest_request_scope.active.get()
        if not unsafe and scope is not None and self._native_checkpoint_unsafe and self._checkpoint_guard_scope is not scope:
            return
        owner = scope if unsafe else None
        if unsafe and self._native_checkpoint_unsafe and self._checkpoint_guard_scope is not scope:
            # A separate writer has also fenced the save. A guest may not release it.
            owner = None
        self._checkpoint_guard_scope = owner
        self._native_checkpoint_unsafe = unsafe

    async def service_guest_native_batch(self, bridge: Bridge) -> None:
        if self.stopping or self.native_checkpoint_unsafe or self.native_requests.empty():
            return
        visit = (self.zone_epoch, self.last_game.get("map"))
        deadline = time.monotonic() + _NATIVE_REQUEST_PASS_SECONDS
        # An action already in progress must finish. Only start additional work while
        # the same world is playable and before the next pass would be crowded out.
        can_batch = not self.transitioning and not self.party.get("wipe")
        await self.service_guest_native_requests(bridge)
        if not can_batch:
            return
        for _ in range(_NATIVE_REQUESTS_PER_PASS - 1):
            if (self.native_requests.empty() or self.stopping or self.native_checkpoint_unsafe
                    or self.transitioning or self.party.get("wipe") or self.last_game.get("state") != "hosting"
                    or (self.zone_epoch, self.last_game.get("map")) != visit or time.monotonic() >= deadline):
                break
            await self.service_guest_native_requests(bridge)

    def native_request_refusal(self, entry: NativeGuestRequest, *,
                               command_scope: guest_request_scope.GuestRequestScope | None = None) -> str | None:
        if (self.authenticated_guest(entry.guest_id) != entry.identity
                or self.guest_lease_ids().get(entry.identity[1]) != entry.lease
                or entry.transport_current is not None and not entry.transport_current()):
            return "guest_not_active"
        checkpoint_blocked = (self.native_checkpoint_unsafe and
                              (command_scope is None or self._checkpoint_guard_scope is not command_scope))
        if (entry.visit != self.native_request_visit()
                or self.stopping or checkpoint_blocked or self.last_game.get("state") != "hosting"):
            return "game_snapshot_unavailable"
        return None

    def next_guest_native_request(self) -> NativeGuestRequest | None:
        while not self.native_requests.empty():
            try:
                entry = self.native_requests.get_nowait()
            except asyncio.QueueEmpty:
                break
            if entry.response.done():
                continue
            error = self.native_request_refusal(entry)
            if error is None and self.transitioning:
                error = "game_snapshot_unavailable"
            if error is None:
                if self.native_requests.empty():
                    self.native_request_ready.clear()
                return entry
            # Nothing reached the game. Resolve the waiting response and keep
            # the current visit's next valid action eligible in this pass.
            entry.response.set_result({"ok": False, "error": error})
        self.native_request_ready.clear()
        return None

    async def service_guest_native_requests(self, bridge: Bridge) -> None:
        entry = self.next_guest_native_request()
        if entry is None:
            return
        guest_id, request, future = entry.guest_id, entry.request, entry.response
        _, character = entry.identity
        if timing := interaction_timing.active.get():
            timing.host_started(future)
        action = request["action"]
        timed = action in _TIMED_INTERACTIONS
        crate_visit = self.last_game.get("map"), self.zone_epoch
        if timed:
            with contextlib.suppress(OSError):
                self.control.event("host_interaction_started", action=action, operation_id=request["operation_id"])
        scope = guest_request_scope.GuestRequestScope()

        def refuse_unstarted_command():
            reason = self.native_request_refusal(entry, command_scope=scope)
            if reason is not None and self._checkpoint_guard_scope is scope:
                # Nothing reached the game. Unwind only this action's save guard.
                self.native_checkpoint_unsafe = False
            return reason

        scope.refusal = refuse_unstarted_command
        initial_party = self.party
        token = guest_request_scope.active.set(scope)
        try:
            target = request["target"]
            if action in (link.GUEST_LEAVE, link.GUEST_LEAVE_CONFIRM):
                result = await self.guest_leave(bridge, guest_id, character, request)
            elif self.guest_leave_pending(guest_id):
                raise party.RuleError("native_session_leave_pending")
            elif action == "native-pickup":
                result = await self.native_pickup.claim(self, bridge, character, request["operation_id"], target)
            elif action == "native-shop-buy":
                result = await self.native_pickup.buy(self, bridge, character, request["operation_id"], target)
            elif action == native_guest_weapon.SELECT_EQUIPMENT:
                async with self.smg_holds.lock if self.smg_holds is not None else contextlib.nullcontext():
                    result = await native_guest_weapon.select_equipment(
                        self, bridge, character, target, request["operation_id"], resident=self.resident_native_host,
                    )
            elif action == native_guest_weapon.SET_FIRE_MODE:
                result = await native_guest_weapon.store_fire_mode(self, bridge, character, target)
            elif action in native_guest_weapon.GUEST_ACTIONS:
                result = await native_guest_weapon.perform(self, bridge, character, request["operation_id"], action, target)
            elif action == native_guest_melee.SWING:
                guid = native_guest_melee.current_guid(target, self.zone_epoch)
                async with self.smg_holds.lock if self.smg_holds is not None else contextlib.nullcontext():
                    result = await native_guest_melee.perform(self, bridge, action, character, guid, request["operation_id"])
            elif action == native_guest_melee.INPUT and self.melee_input:
                async with self.smg_holds.lock if self.smg_holds is not None else contextlib.nullcontext():
                    result = await self.melee_input.request(bridge, character, target, request["operation_id"])
            elif action == native_guest_melee.CONTACT_REPORT and self.melee_input:
                result = await self.melee_input.report(bridge, character, target, request["operation_id"])
            elif action == native_host_dig_live.GUEST_ACTION:
                result = await native_host_dig_live.guest_dig(self, bridge, character, target, request["operation_id"])
            elif action == native_host_dig_live.COLLECT:
                result = await native_host_dig_live.collect(self, bridge, character, target, request["operation_id"])
            elif action in (native_guest_armor.ACTION, native_guest_armor.HELMET_ACTION):
                result = await native_guest_armor.perform(self, bridge, character, request["operation_id"], action, target)
            elif action == native_guest_consumable.PERSONAL:
                result = await native_guest_consumable.use_personal(self, bridge, character, target, request["operation_id"])
            elif action == native_guest_consumable.COOKED_MEAL:
                result = await native_guest_consumable.use_cooked_meal(self, bridge, character, target, request["operation_id"])
            elif action in native_guest_consumable.RESULT:
                result = await native_guest_consumable.use(self, bridge, character, target, request["operation_id"], action=action)
            elif action == native_loot.PROJECTION_PERMISSION and self.resident_native_host:
                result = await native_loot.permit_streamed_projection(self, bridge, character, target)
            elif action in ("native-loot-inspect", "native-loot-open", "native-loot-claim"):
                result = await native_loot.perform(self, bridge, character, action.removeprefix("native-loot-"),
                                                   target, request["operation_id"], defer_save=True,
                                                   resident=self.resident_native_host)
            elif action == native_crate_outcome.REPORT:
                result = await native_crate_outcome.accept(
                    self, bridge, character, target, request["operation_id"], resident=self.resident_native_host,
                )
            elif action == native_loot.LOCKPICK:
                result = await native_loot.settle_lockpick(
                    self, bridge, character, target, request["operation_id"], resident=self.resident_native_host,
                )
            elif action in native_loot.PRY_TOOL_ACTIONS.values():
                async with self.smg_holds.lock if self.smg_holds is not None else contextlib.nullcontext():
                    result = await native_loot.use_vehicle_pry_tool(self, bridge, character, target, request["operation_id"], action)
            elif action == native_ladder.ACTION:
                result = await native_ladder.apply(self, bridge, character, target, request["operation_id"])
            elif action == native_stock_door.ACTION:
                result = await self.stock_doors.dispatch(
                    self, bridge, character, target, request["operation_id"], future, resident=self.resident_native_host,
                )
                if result is None:
                    return
            elif action in native_stock_switch.ACTIONS:
                result = await native_stock_switch.interact(self, bridge, character, target, request["operation_id"], action)
            elif action in native_stock_door.PRY_ACTIONS.values():
                kind = action.removeprefix("native-guest-door-")
                async with self.smg_holds.lock if self.smg_holds is not None else contextlib.nullcontext():
                    result = await native_stock_door.pry(self, bridge, character, target, request["operation_id"], kind)
            elif action == native_inventory.SORT:
                result = await native_inventory.sort_backpack(self, bridge, character, target, request["operation_id"])
            elif action == native_inventory.STORE_EQUIPMENT:
                result = await native_inventory.store_equipment(self, bridge, character, target, request["operation_id"])
            elif action == native_inventory.UNEQUIP:
                result = await native_inventory.store_equipment(
                    self, bridge, character, target, request["operation_id"], unequip=True)
            elif action == native_flare.ACTION:
                result = await native_flare.perform(self, bridge, character, target, request["operation_id"])
            elif action == native_flare.RESIDENT:
                result = await native_flare.perform_resident(self, bridge, guest_id, character, request["operation_id"], target)
            elif action == native_guest_ui.ACTION:
                result = await native_guest_ui.capture(self, bridge, character, target)
            elif action == native_guest_inventory.ACTION:
                result = await self.guest_inventory_snapshots.read(
                    self, bridge, guest_id, character, request["operation_id"], target)
            elif action == native_inventory_layout.ACTION:
                result = await self.guest_inventory_layouts.apply(
                    self, bridge, guest_id, character, request["operation_id"], target)
            elif action == native_resident_consumable.ACTION:
                result = await self.guest_personal_consumables.apply(
                    self, bridge, guest_id, character, request["operation_id"], target)
            elif action == native_sealed_package.ACTION and self.resident_native_host:
                result = await self.resident_sealed_packages.guest(
                    self, bridge, guest_id, character, request["operation_id"], target)
            elif action == native_resident_passives.ACTION:
                result = await self.guest_passive_ticks.apply(
                    self, bridge, guest_id, character, request["operation_id"], target)
            elif action == native_stock_quest_journal.PHOTO:
                result = await self.stock_quest_journal.record_photo(
                    self, bridge, guest_id, character, request["operation_id"], target)
            elif action == native_stock_quest_journal.DIALOGUE:
                result = await self.stock_quest_journal.record_dialogue(
                    self, bridge, guest_id, character, request["operation_id"], target)
            elif action == native_stock_quest_journal.DIALOGUE_TURNIN:
                result = await native_board_contract.dialogue_turnin(
                    self, bridge, guest_id, character, request["operation_id"], target)
            elif action in native_resident_combat.ACTIONS:
                result = await self.resident_combat.apply(
                    self, bridge, guest_id, character, request["operation_id"], target, action)
            elif action == native_wallet.REPORT:
                result = await native_wallet.settle(self, bridge, character, target, request["operation_id"])
            elif action == native_inventory_grant.REPORT:
                result = await native_inventory_grant.accept(self, bridge, character, target, request["operation_id"])
            elif action == "native-inventory-list":
                offset = target if target is not None else "0"
                if not isinstance(offset, str) or not offset.isascii() or not offset.isdigit() or len(offset) > 4:
                    raise party.RuleError("invalid_inventory_offset")
                result = await native_inventory.inspect(self, bridge, character, int(offset))
            elif action == native_stash.LIST:
                result = await native_stash.inspect(self, bridge, character, target)
            elif action == native_stash.MOVE:
                async with self.smg_holds.lock if self.smg_holds is not None else contextlib.nullcontext():
                    result = await native_stash.move(self, bridge, character, target, request["operation_id"])
            elif action in (native_inventory.SPLIT, native_inventory.TAKE_AMMO, native_inventory.MERGE):
                result = await native_inventory.split_stack(self, bridge, character, target, request["operation_id"],
                                                            unload=action == native_inventory.TAKE_AMMO,
                                                            merge=action == native_inventory.MERGE)
            elif action in native_guest_drop.ACTIONS:
                async with self.smg_holds.lock if self.smg_holds is not None else contextlib.nullcontext():
                    result = await native_guest_drop.perform(self, bridge, character, action, target, request["operation_id"])
            elif action == "native-quest-list":
                result = {"native_quest_page": native_quest_catalog.page(await self.read_quest_catalog(bridge), target)}
            elif action == native_broker.INTERACT:
                result = await native_broker.interact(self, bridge, character, target)
            elif action == native_broker.RESIDENT_INTERACT and self.resident_native_host:
                result = await native_broker.interact_resident(self, bridge, character, target)
            elif action == native_broker.RESIDENT_ACCEPT and self.resident_native_host:
                result = await native_broker.accept_resident(self, bridge, character, target)
            elif action in (native_dialogue.OPEN, native_dialogue.CHOOSE):
                if not self.dialogue_sessions:
                    raise party.RuleError("native_dialogue_unavailable")
                result = await self.dialogue_sessions.act(self, bridge, character, action, target, request["operation_id"])
            elif action in (native_borough_barter.ACTION, native_borough_barter.CRAFT_ACTION):
                result = await native_borough_barter.trade(self, bridge, character, target, request["operation_id"], action=action)
            elif action == native_borough_barter.CRAFT_PREFLIGHT:
                result = await native_borough_barter.preflight(self, bridge, character)
            elif action in native_mosby_tape.PREFLIGHTS or action == native_mosby_tape.READINGS_PREFLIGHT:
                result = await native_mosby_tape.preflight(self, bridge, character, action, target)
            elif action == native_mindcore.PREFLIGHT:
                result = await native_mindcore.preflight(self, bridge, character, target)
            elif action == native_mindcore.UPLOAD:
                result = await native_mindcore.upload(self, bridge, character, target, request["operation_id"])
            elif action == native_mindcore_carry.ACTION and self.mindcore_carry:
                result = await self.mindcore_carry.operate(character, native_mindcore_carry.Request.parse(target))
            elif action == native_resident_scientist.ACTION and self.resident_native_host:
                result = await native_resident_scientist.settle(self, bridge, character, target)
            elif action == native_prototype_drill.PREFLIGHT:
                result = await native_prototype_drill.preflight(self, bridge, character, action, target)
            elif action in native_mosby_tape.CONVERSIONS:
                result = await native_mosby_tape.convert(self, bridge, character, target, request["operation_id"],
                                                        profile=native_mosby_tape.CONVERSIONS[action])
            elif action == native_wire_quest.PREFLIGHT:
                if target is not None:
                    raise party.RuleError("native_wire_quest_has_fixed_board")
                result = await native_wire_quest.preflight(self, bridge, character)
            elif action == native_turret_photo.PREFLIGHT:
                if target is not None:
                    raise party.RuleError("native_turret_photo_has_fixed_board")
                result = await native_turret_photo.preflight(self, bridge, character)
            elif action == native_turret_photo.CAPTURE:
                result = await native_turret_photo.advance(self, bridge, character, action, target)
            elif action == native_turret_photo.BOARD_LIST:
                result = await native_turret_photo.offers(self, bridge, character, target)
            elif action == native_board_contract.CATALOG:
                specialists = (() if self.resident_native_host else
                               native_wire_board.catalog_specialists(self.last_game.get("map"), target))
                result = await native_board_contract.catalog(
                    self, bridge, character, target, specialized=specialists,
                    excluded=() if self.resident_native_host else native_quest.AUTHORED_BOARD_ACTIONS - specialists)
            elif action == native_turret_photo.SHUTTER:
                result = await native_turret_photo.shutter(self, bridge, character, target, request["operation_id"])
            elif action == native_turret_photo.STOCK_SHUTTER:
                result = await native_turret_photo.stock_shutter(self, bridge, character, target, request["operation_id"])
            elif action in native_computer_board.PREFLIGHTS and target is None:
                result = await native_computer_board.preflight(self, bridge, character, spec=native_computer_board.PREFLIGHTS[action])
            elif action == native_meet_broker.PREFLIGHT and target is None:
                result = await native_meet_broker.preflight(self, bridge, character)
            elif action in native_flood_jammer.PREFLIGHTS and target is None:
                result = await native_flood_jammer.preflight(self, bridge, character, native_flood_jammer.COMMANDS[action])
            elif action == native_subway_valve.PREFLIGHT:
                result = await native_subway_valve.preflight(self, bridge, character, target)
            elif action == native_subway_valve.ACTIVATE:
                result = await native_subway_valve.activate(self, bridge, character, target)
            elif action == "native-wipe-items":
                result = native_inventory_death.items(self, character, target)
            elif action == native_resident_bags.RECOVER:
                if self.resident_native_host:
                    result = await self.resident_bags.recover(self, bridge, character, target, request["operation_id"])
                else:
                    result = await native_inventory_death.recover(self, bridge, character, target, request["operation_id"])
            elif action == native_resident_bags.PAGE and self.resident_native_host:
                result = await self.resident_bags.page(self, bridge, character, target)
            elif action in native_finite_shop.ACTIONS:
                result = await native_finite_shop.perform(self, bridge, character, action, target, request["operation_id"],
                                                          merchant=request.get("merchant"), screen=request.get("screen"))
            elif action in native_resident_barter.ACTIONS and self.resident_native_host and self.native_shop_view:
                result = await self.resident_barter.perform(self, bridge, guest_id, character, action, target,
                                                            request["operation_id"], screen=request.get("screen"))
            elif action == native_trade_screen.PRESENCE and self.resident_native_host and self.native_shop_view:
                result = await native_trade_screen.perform(self, bridge, guest_id, character, target)
            elif action == native_resident_sewer.ACTION and self.resident_native_host:
                result = await self.resident_sewer.perform(self, bridge, character, request["operation_id"], target)
            elif action in (native_npc_barter.OPEN, native_npc_barter.EXCHANGE):
                result = await native_npc_barter.perform(self, bridge, character, action, target, request["operation_id"])
            elif action == native_loose_pickup.CLAIM:
                result = await native_loose_pickup.claim(self, bridge, character, target, request["operation_id"])
            elif action in resident_drops.ACTIONS and self.resident_native_host:
                result = await self.resident_drops.perform(self, bridge, character, action, target, request["operation_id"])
            elif action == native_resident_placed_pickup.ACTION and self.resident_native_host:
                result = await self.resident_placed_pickups.claim(self, bridge, character, target, request["operation_id"])
            elif action == native_critters.ACTION:
                result = await native_critters.pickup(self, bridge, character, target, request["operation_id"])
            elif action == native_mushrooms.CLAIM:
                result = await native_mushrooms.claim(self, bridge, character, target, request["operation_id"])
            elif action == native_prop_carry.ACTION:
                result = await self.prop_carry.operate(bridge, character, target)
            elif action == native_authored_pickup.ACTION:
                result = await native_authored_pickup.claim(self, bridge, character, target, request["operation_id"])
            elif action == native_stock_enemy_drops.CLAIM:
                result = await native_stock_enemy_drops.claim(self, bridge, character, target, request["operation_id"])
            elif action == native_enemy_loot.CLAIM:
                result = await native_enemy_loot.claim(self, bridge, character, target, request["operation_id"])
            else:
                result = await native_quest.action(self, bridge, character, action, target, operation=request["operation_id"])
            reply = {"ok": True, **result}
        except (OSError, RuntimeError, ValueError) as error:
            reply = {"ok": False, "error": str(error)}
        except _REQUEST_HANDLER_ERRORS as error:
            effect = scope.first_effect or ("party_publication" if self.party is not initial_party else None)
            unsafe = bool(effect or self.native_checkpoint_unsafe or self.stopping or self.transitioning)
            if unsafe:
                self.native_checkpoint_unsafe = True
            self.log_guest_request_fault(request, error, stage="dispatch", effect=effect, contained=not unsafe)
            if unsafe:
                if not future.done():
                    future.set_result({"ok": False, "error": "native_checkpoint_unsafe"})
                raise
            reply = {"ok": False, "error": "native_request_failed"}
        finally:
            guest_request_scope.active.reset(token)
        if not future.done():
            try:
                roll = reply.get("native_loot_roll")
                if isinstance(roll, dict) and crate_visit == (self.last_game.get("map"), self.zone_epoch):
                    area, _ = crate_visit
                    rolls = native_loot.published_for_host(self, area)
                    # A replay can still return its original receipt after the roll has changed.
                    if rolls.get(roll.get("crate")) == roll:
                        reply[native_loot.ROLL_REVISION] = self.crate_publication.observe(rolls, crate_visit)
                if reply["ok"] and (cue := self.pickup_audio.frame(
                        self.last_game, self.zone_epoch, operation=request["operation_id"])):
                    reply[native_pickup_audio.KEY] = cue
                if (action in native_finite_shop.TRADE_REPORTS and self.native_shop_view and self.resident_native_host
                        and (transfer := reply.get(native_finite_shop.TRADE_REPORTS[action]))
                        and request.get("merchant") == transfer["actor"]
                        and entry.visit == self.native_request_visit()):
                    with contextlib.suppress(LocalCommandDeferred, TimeoutError, link.LinkError):
                        catalog = await native_finite_shop.read_trade_catalog(bridge, transfer)
                        if catalog is not None and entry.visit == self.native_request_visit():
                            combined = {**reply, "native_finite_shop": catalog}
                            link._encode_action(combined)
                            reply = combined
            except (OSError, RuntimeError, ValueError, *_REQUEST_HANDLER_ERRORS) as error:
                # Optional presentation cannot replace a completed action's receipt.
                self.log_guest_request_fault(request, error, stage="reply_metadata", effect=None, contained=True)
            if not future.done():
                future.set_result(reply)
            if timed:
                with contextlib.suppress(OSError):
                    self.control.event("host_interaction_finished", action=action,
                                       operation_id=request["operation_id"], ok=reply["ok"])

    def log_guest_request_fault(self, request, error, *, stage, effect, contained):
        trace = error.__traceback__
        while trace.tb_next is not None:
            trace = trace.tb_next
        code = trace.tb_frame.f_code
        operation = request.get("operation_id")
        if not isinstance(operation, str) or not party.REQUEST_ID.fullmatch(operation):
            operation = None
        with contextlib.suppress(OSError):
            self.control.event("host_guest_request_fault", action=request["action"], operation_id=operation,
                               stage=stage, effect=effect, contained=contained, error_type=type(error).__name__,
                               source=os.path.basename(code.co_filename), function=code.co_name, line=trace.tb_lineno)

    async def read_quest_catalog(self, bridge: Bridge) -> dict:
        if self.last_game.get("state") != "hosting" or self.transitioning or self.stopping:
            raise party.RuleError("native_quest_catalog_unavailable")
        snapshot = await bridge.command("native-quest-catalog", timeout=7)
        catalog = snapshot.get("native_quest_catalog")
        if (snapshot.get("state") != "hosting" or snapshot.get("map") != self.last_game.get("map")
                or not catalog or catalog["sequence"] != snapshot.get("sequence")):
            raise RuntimeError("The stock quest catalog did not return a complete native frame")
        self.last_game, self.last_seen = snapshot, time.monotonic()
        return catalog

    async def project_gameplay(self, bridge: Bridge) -> None:
        now = time.monotonic()
        if self.last_game.get("state") != "hosting" or now < self.next_projection:
            return
        try:
            await project_players(bridge, self.last_game, self.public_gameplay(), client=False)
            await native_inventory_death.project_bags(self, bridge, "host", native_inventory_death.visible_bags(self.party, "host"))
            await native_authored_pickup.project(self, bridge, self.party.get(native_authored_pickup.STATE_KEY, {}))
            if self.native_loot_input:
                snapshot = await native_loot.project_opened(bridge, self.last_game, self.party.get(native_loot.STATE_KEY, {}))
                if snapshot is not self.last_game:
                    self.last_game, self.last_seen = snapshot, time.monotonic()
            await native_rewards.settle(self, bridge)
            await native_wire_quest.settle(self, bridge)
            await native_wire_quest.settle(self, bridge, native_meet_broker.REWARDS)
            await native_mosby_tape.settle(self, bridge)
            await native_prototype_drill.settle(self, bridge)
            await native_subway_valve.settle(self, bridge)
            if not self.fixtures:
                return
            if self.native_guest:
                await self.native_pickup.restore(self, bridge)
            money = self.party["economy"]["wallet"]
            quest_paid = any(row.get("step") == native_quest.COMPLETED
                             for row in self.party.get("native_quests", {}).values())
            if ((self.party["economy"]["quest_completed"] or quest_paid
                 or self.party["economy"].get("native_wallet_active"))
                    and self.last_game.get("native_wallet") != money):
                await bridge.command("wallet-set", str(money), timeout=4)
            if self.party["loot"] is None:
                if self.last_game["map"] != MAP:
                    return
                host = _pawn(self.last_game, "local")
                if not host or any(axis is None for axis in host["location"]):
                    return
                x, y, z = host["location"]
                position = [x + 30, y + 100, z - 55]
                await bridge.command("loot-spawn", party.LOOT_ID, *(str(axis) for axis in position), timeout=4)
                candidate = party.load_party(self.party)
                party.seed_loot(candidate, self.last_game["map"], position)
                self.checkpoint(candidate)
                self.party = candidate
                self.marker_ready = True
            else:
                loot = self.party["loot"]
                desired = loot["claimed_by"] is None
                if loot["map"] == self.last_game["map"] and desired != self.marker_ready:
                    if desired:
                        await bridge.command("loot-spawn", loot["id"],
                                             *(str(axis) for axis in loot["position"]), timeout=4)
                    else:
                        await bridge.command("loot-clear", loot["id"], timeout=4)
                    self.marker_ready = desired
        except (OSError, RuntimeError) as error:
            self.next_projection = time.monotonic() + 2
            self.control.event("gameplay_projection_error", reason=str(error))

    async def stock_respawn_marker(self, bridge: Bridge, rest: dict) -> dict:
        if rest["bed"]:
            return await self.blue_arrival(bridge, rest)
        snapshot = await bridge.command("native-wipe-fallback", timeout=6)
        proof = snapshot.get("native_blue_arrival", {})
        if (snapshot.get("state") != "hosting" or snapshot.get("map") != rest["destination"]
                or proof.get("destination") != rest["destination"] or proof.get("bed") != ""
                or proof.get("placement") != "player_start" or not proof.get("actor", "").endswith(".PlayerStart_4")
                or len(proof.get("location", [])) != 3 or any(axis is None for axis in proof["location"])):
            raise RuntimeError("The default stock game-over arrival was not verified")
        return snapshot

    async def stock_wipe_arrival(self, bridge: Bridge, transport) -> dict:
        snapshot, rest = await self.blue_route(bridge, "native-wipe-route")
        self.last_game, self.last_seen = snapshot, time.monotonic()
        destination = rest["destination"]
        roles = self.roles()
        staying = destination == self.last_game["map"]
        if self.travel_refusal(destination, roles, respawning=True, staying=staying):
            raise RuntimeError("The exact stock respawn destination is unavailable")
        self.transitioning = True
        try:
            if staying:
                observed = await self.stock_respawn_marker(bridge, rest)
                await self.place_party_in_zone(bridge, roles, observed)
            else:
                await self.switch_zone(bridge, transport, destination, "Bed", roles, respawn_plan=rest)
        finally:
            self.transitioning = False
        if self.last_game.get("map") != destination:
            raise RuntimeError("The party did not reach the host's stock rest")
        return _pawn(self.last_game, "local")

    async def settle_wipe(self, bridge: Bridge, transport) -> None:
        now = time.time()
        draft = self.party["wipe"]
        if not draft:
            roles = self.roles()
            draft = party.begin_when_all_down(self.party, Host.wipe_roster(self, roles),
                                              self.authoritative_pawns(roles), now)
            if not draft:
                return
            candidate = party.load_party(self.party)
            candidate["wipe"] = draft
            self.checkpoint(candidate)
            self.party = candidate
        if holds := getattr(self, "smg_holds", None):
            await holds.settle(bridge, stop_all=True)
        stock_rest = bool(self.native_guest and self.native_zones and self.native_profile is not None
                          and self.last_game.get("map") in self.allowed_maps - PLAYTEST_MAPS)
        if stock_rest and "native" not in draft:
            rules = self.last_game.get("native_rules") or self.store.status()["world"].get("native_observation", {}).get("native_rules", {})
            fixture = self.party["death_rules"]
            extraction = rules.get("extraction_mode") == 1
            configured = fixture["keep_slots"] if self.fixtures else None
            if extraction or configured is not None or (self.fixtures and fixture["drop_backpacks"]):
                slots = configured if configured is not None else rules.get("items_kept_on_death")
                if type(slots) is not int or not 0 <= slots <= 10:
                    raise RuntimeError("The exact host stock wipe retention setting is unavailable")
                drops = fixture["drop_backpacks"] if configured is not None else (
                    rules.get("drop_bone_pile") == 1 or (self.fixtures and fixture["drop_backpacks"]))
                owners = native_inventory_death.owner_pawns(self)
                guests = frozenset(draft["roster"]) - {"host"}
                leased = native_inventory_death.leased_characters(self.store.status()) & guests
                if not owners["host"] or any(bool(owners.get(actor)) != (actor in leased) for actor in guests):
                    return
                was_transitioning = self.transitioning
                self.transitioning = True
                try:
                    frozen = await native_inventory_death.freeze(
                        self, bridge, draft["id"], draft["roster"], keep_slots=slots, drop_backpacks=drops,
                        lose_slot=extraction and configured is None and rules.get("lose_slot_per_death") == 1,
                        offline_owners=guests - leased,
                    )
                    candidate = party.load_party(self.party)
                    candidate["wipe"].update(native=frozen, keep_slots=slots, drop_backpacks=drops, deadline=None)
                    self.checkpoint(candidate)
                    self.party = candidate
                    draft = self.party["wipe"]
                    now = time.time()
                except native_inventory_death.WipeOwnersChanged:
                    return
                finally:
                    self.transitioning = was_transitioning
        required = None
        if draft.get("native") and draft["keep_slots"]:
            # An active or temporarily disconnected guest keeps their turn.
            # Expired leases stop blocking the party but keep their stock escrow.
            leased = native_inventory_death.leased_characters(self.store.status())
            required = {"host"} | (leased & set(draft["roster"]))
        result = wipe.finish_wipe(draft, now, required=required)
        if result is None:
            return
        checkpoint = result["checkpoint"]
        if draft.get("native"):
            was_transitioning = self.transitioning
            self.transitioning = True
            try:
                if not await native_inventory_death.settle(self, bridge, draft):
                    return
            finally:
                self.transitioning = was_transitioning
        if self.dream_isolated(self.last_game) and native_dream.visit(self.party):
            await self.advance_dream(bridge, transport, wiped=True)
            if native_dream.visit(self.party):
                return
            checkpoint = _pawn(self.last_game, "local")
        elif stock_rest:
            checkpoint = await self.stock_wipe_arrival(bridge, transport)
        elif checkpoint["map"] != self.last_game.get("map"):
            outcome = await self.travel(bridge, transport, checkpoint["map"], respawning=True)
            if not outcome["ok"]:
                raise RuntimeError("Rest checkpoint is unavailable")
        candidate = party.load_party(self.party)
        candidate["players"].update(result["players"])
        candidate["backpacks"].update(result["backpacks"])
        x, y, z = checkpoint["location"]
        for offset, actor in enumerate(("host", *[name for name in draft["roster"] if name != "host"])):
            candidate["pending_spawns"][actor] = {"map": checkpoint["map"],
                                                  "location": [x + 110 * offset, y, z]}
            if stock_rest:
                candidate["pending_spawns"][actor]["at_native_rest"] = True
        candidate["wipe"] = None
        revision = await self.checkpoint_native(bridge, candidate)
        self.party = candidate
        self.control.event("party_respawn_committed", wipe_id=result["wipe_id"], revision=revision,
                           backpack_ids=list(result["backpacks"]), stock_rest=stock_rest,
                           map=checkpoint["map"], location=checkpoint["location"])

    async def apply_pending_spawns(self, bridge: Bridge) -> None:
        for role, actor in self.roles().items():
            spot = self.party["pending_spawns"].get(actor)
            name, binding = self.role_pawn(role)
            if not spot or name not in self.last_game.get("pawns", {}):
                continue
            native_respawn = self.native_guest and bool(spot.get("at_native_rest"))
            if spot["map"] != self.last_game.get("map") and not native_respawn:
                candidate = party.load_party(self.party)
                candidate["pending_spawns"].pop(actor, None)
                self.checkpoint(candidate)
                self.party = candidate
                continue
            try:
                if self.native_guest:
                    body = self.last_game["pawns"][name]
                    if body["health"] is None or body.get("max_health") is None:
                        continue
                    # A late return uses the current safe spawn, including after later travel.
                    location = body["location"] if native_respawn else spot["location"]
                    if any(axis is None for axis in location):
                        continue
                    spot = {"location": location, "health": body["max_health"]}
                state = await bridge.restore(name, spot, binding=binding, respawning=native_respawn)
            except (OSError, RuntimeError) as error:
                self.control.event("respawn_placement_pending", actor=actor, reason=str(error))
                continue
            if native_respawn and not state:
                continue
            if state:
                self.last_game = state
                self.last_seen = time.monotonic()
            candidate = party.load_party(self.party)
            candidate["pending_spawns"].pop(actor, None)
            require_guest_frames = frozenset({actor}) if native_respawn and actor != "host" else frozenset()
            await self.checkpoint_native(bridge, candidate, require_guest_frames=require_guest_frames)
            self.party = candidate

    def _invitation_address(self, address) -> str:
        address = address or self.bind
        if (not isinstance(address, str) or not address.strip() or len(address) > 253
                or any(character.isspace() for character in address) or address in {"0.0.0.0", "::"}):
            raise ValueError("Supply a reachable host address for the invitation")
        return address

    def guest_features(self) -> dict:
        if self.resident_native_host:
            return {"native_zones": self.native_zones, "expanded_zones": self.expanded_zones,
                    "native_loot_input": self.native_loot_input, "native_wire_board": self.wire_board_enabled,
                    "native_shop_view": self.native_shop_view}
        return {
            "native_zones": self.native_zones, "native_zone_walls": self.native_zone_walls,
            "native_guest_controls": self.native_guest_controls,
            "native_guest_held_fire": self.smg_holds is not None,
            "expanded_zones": self.expanded_zones,
            "native_shop_view": self.native_shop_view,
            "native_loot_input": self.native_loot_input,
            "native_broker_input": self.broker_input,
            "native_wipe_view": self.wipe_view_enabled,
            "native_wire_board": self.wire_board_enabled,
            "native_dialogue": self.dialogue_sessions is not None,
            "native_dialogue_mosby": bool(self.dialogue_sessions and native_dialogue.SCIENTIST_SHOP in self.dialogue_sessions.maps),
            "native_dialogue_shopkeep": bool(self.dialogue_sessions and native_dialogue.SHOPKEEP in self.dialogue_sessions.maps),
            "native_dialogue_mama": bool(self.dialogue_sessions and BOROUGH in self.dialogue_sessions.maps),
            "native_dialogue_sewer": bool(self.dialogue_sessions and native_dialogue.CISTERN in self.dialogue_sessions.maps),
            "native_guest_mre": self.guest_mre,
            "native_mosby_station": self.mosby_station_enabled,
            "native_mindcore_view": self.mindcore_view_enabled,
        }

    def _write_invitation(self, guest: dict, address: str, event: str) -> dict:
        file = self.control.run / "invites" / f"{guest['guest_id']}.invite.json"
        write_json(file, {
            "schema": 1, "certificate": self.identity.certificate_pem,
            "host": address, "port": self.port, "guest_id": guest["guest_id"],
            "credential": guest["credential"], "character_id": guest["character_id"],
            "game_build": self.game_build, "protocol_version": PROTOCOL,
            **self.guest_features(),
        })
        self.control.event(event, guest_id=guest["guest_id"], character_id=guest["character_id"])
        return {"invite_file": str(file), "guest_id": guest["guest_id"], "character_id": guest["character_id"]}

    def invite(self, request: dict) -> dict:
        address = self._invitation_address(request.get("address"))
        guest = self.store.issue_invitation(request.get("name"), request.get("character"))
        return self._write_invitation(guest, address, "invite_created")

    def refresh_invitation(self, request: dict) -> dict:
        guest = request.get("target")
        try:
            if not isinstance(guest, str) or str(uuid.UUID(guest)) != guest:
                raise ValueError
        except ValueError as error:
            raise ValueError("Choose an existing invitation's exact guest ID") from error
        folder = self.control.run.resolve() / "invites"
        file = folder / f"{guest}.invite.json"
        if file.resolve() != file or not file.is_file():
            raise ValueError("The campaign's original invitation is unavailable")
        invite = read_json(file, limit=32_768)
        if (not isinstance(invite, dict) or invite.get("schema") != 1 or invite.get("guest_id") != guest
                or invite.get("certificate") != self.identity.certificate_pem or not isinstance(invite.get("host"), str)):
            raise ValueError("The invitation does not belong to this campaign host")
        linked = self.store.list_characters(guest, invite.get("credential"))
        if invite.get("character_id") not in {character["character_id"] for character in linked}:
            raise ValueError("The invitation's selected character is unavailable")
        address = self._invitation_address(invite["host"])
        return self._write_invitation(invite, address, "invite_refreshed")

    async def place_new_guest(self, bridge: Bridge, pawn: dict) -> dict | None:
        host = _pawn(self.last_game, "local")
        if not host or any(axis is None for axis in host["location"] + pawn["location"]):
            return None
        if self.last_game["map"] == SLATE and self.dream_isolated(self.last_game):
            placed = await bridge.command("native-dream-place-guest", pawn["name"], timeout=5)
            current = placed.get("pawns", {}).get("guest", {})
            lead = placed.get("pawns", {}).get("local", {})
            if (not self.dream_isolated(placed) or current.get("name") != pawn["name"]
                    or not lead or math.dist(lead["location"], current["location"]) > party.INTERACT_RANGE):
                raise RuntimeError("The enrolled guest's Slate descent placement could not be verified")
            self.control.event("guest_slate_descent_placed", pawn=pawn["name"],
                               host_position=lead["location"], guest_position=current["location"])
            return placed
        point = host["location"]
        if math.dist(point, pawn["location"]) <= party.INTERACT_RANGE:
            return None
        for candidate in guest_arrival_positions(point):
            try:
                restored = await bridge.restore("guest", {"location": candidate})
                placed = _pawn(restored or {}, "guest")
                if placed and None not in placed["location"] and math.dist(point, placed["location"]) <= party.INTERACT_RANGE:
                    return restored
            except (RuntimeError, TimeoutError):
                continue
        self.control.event("safe_spawn_unavailable", character_id=self.guest["character_id"])

    async def recover_joining_pawn(self, bridge, transport, result) -> bool:
        reservation, joining = result.reservation, result.joining
        if (not self.native_zones or not self.native_guest or self.transitioning or self.stopping
                or self.party["wipe"] or not self.last_game.get("native_roster_spawn_ready")
                or not reservation or not joining or not transport.connected(reservation.guest_id)):
            self.native_restart_candidate = None
            return False
        if self.native_restart_attempted == reservation.id:
            return False
        key = reservation.id, joining
        candidate = self.native_restart_candidate
        now = time.monotonic()
        if candidate is None or candidate[:2] != key:
            self.native_restart_candidate = (*key, now)
            return False
        if now - candidate[2] < 2:
            return False
        self.native_restart_attempted = reservation.id
        source = self.last_game.get("map")
        try:
            snapshot = await bridge.command("native-roster-restart-player", *joining, timeout=4)
            proof = snapshot.get("native_roster_spawn", {})
            if (snapshot.get("state"), snapshot.get("map"), proof.get("map"), proof.get("connection"),
                proof.get("controller")) != ("hosting", source, source, *joining) or not proof.get("pawn"):
                raise RuntimeError("The stock restart did not verify the exact joining pawn")
            self.last_game, self.last_seen = snapshot, time.monotonic()
            self.control.event("native_joining_pawn_restarted", reservation_id=reservation.id, **proof)
            return True
        except LocalCommandNotSubmitted:
            self.native_restart_attempted = None
            self.native_restart_candidate = (*key, time.monotonic())
            return False
        except (OSError, TimeoutError, RuntimeError) as error:
            self.control.event("native_joining_pawn_restart_refused", reservation_id=reservation.id, reason=str(error))
            return False

    async def enrolled_pawn(self, bridge, pawn: dict | None, transport) -> dict | None:
        if self.enrollment is None:
            return pawn
        if self.guest is None:
            return None
        guest_id = self.guest["guest_id"]
        result = self.enrollment.observe(self.last_game)
        if await self.recover_joining_pawn(bridge, transport, result):
            result = self.enrollment.observe(self.last_game)
            pawn = self.last_game.get("pawns", {}).get("guest")
        if result.state == "bound":
            binding = result.assignment
            self.control.event("native_guest_enrolled", guest_id=binding.guest_id, driver=binding.driver,
                               connection_id=binding.connection_id, pawn=binding.pawn)
        elif result.state == "aborted" and result.reservation and result.reservation.guest_id == guest_id:
            self.control.event("native_guest_enrollment_aborted", guest_id=guest_id, reason=result.reason)
            self.disconnected(guest_id)
            await transport.release_guest(guest_id)
        elif (result.reason == "known_connection_missing" and not self.last_game.get("remote_clients")
              and self.enrollment.retire(guest_id, self.last_game).state == "released"):
            if self.resident_native_host and self.guest_pawn:
                self.queue_resident_guest_departure(self.guest["character_id"], self.guest_pawn)
            self.guest_pawn = None
            if self.guest["disconnected"] is None:
                self.enrollment.reserve(guest_id, self.guest["character_id"], self.last_game)
        binding = self.enrollment.assignments.get(guest_id)
        if (not pawn or not binding or binding.pawn != pawn["name"] or binding.controller != pawn["controller"]
                or result.state in ("aborted", "blocked")):
            return None
        return pawn

    def _raise_if_returned_to_title(self, state: dict) -> None:
        if (state.get("map") == MENU and (state.get("mode"), state.get("state")) in {
                ("host", "opening"), ("idle", "ready")}
                and state.get("server_connection") is False and state.get("remote_clients") == 0):
            self.session_stop_reason = native_session_exit.HOST_RETURNED_TO_TITLE
            self.stopping = True
            raise RuntimeError("The active co-op host returned to the title")

    def observe_host_frame(self, state: dict | None) -> None:
        if state is None or state.get("sequence") == self.last_game.get("sequence"):
            return
        self._raise_if_returned_to_title(state)
        self.last_game = self.world_loot.with_resident_readbacks(state, self.control.generation, self.zone_epoch)
        self.last_seen = time.monotonic()
        if self.resident_native_host and not self.transitioning:
            self.stock_power.observe(self.last_game, self.zone_epoch)

    async def bind_guest_save(self, bridge: Bridge, pawn: str, character: str, saved: dict,
                              health: str, *, binding=None, role: str | None = None, near_host: bool = False) -> bool:
        area = self.last_game.get("map")
        frame = saved.get("native_guest_save")
        recovered_bind = None
        arguments = ()
        if frame:
            if not self.persist_native_guest or self.native_profile is None:
                raise RuntimeError("This guest character requires the staged native save bridge")
            verified = await asyncio.to_thread(native_host_save.guest_record, self.native_profile, frame, character)
            arguments = (verified["slot"],)
        if binding is not None:
            if (binding.pawn, binding.character_id) != (pawn, character):
                raise RuntimeError("The authenticated native guest save scope is unavailable")
            appearance, profile = saved.get("creator_appearance"), saved.get("creator_profile")
            if not frame and self.resident_native_host:
                if bool(appearance) != bool(profile):
                    raise RuntimeError("The native Host requires a complete custom guest profile")
                if appearance:
                    name = self.store.character_names({character})[character]
                    arguments = ("creator", name, appearance, profile)
            elif not frame and appearance:
                arguments = ("-", *appearance.split("|"))
                if profile:
                    arguments += (profile, self.store.character_names({character})[character])
            if self.resident_native_host and near_host:
                arguments += ("near-host",)
            scope = self.last_game.get("save_scope") if self.resident_native_host else None
            options = {"command_id": uuid.uuid4().hex} if scope else {}
            sequence = self.last_game.get("sequence", 0)
            try:
                snapshot = await bridge.command("native-guest-bind-exact", pawn, binding.controller,
                                                binding.connection, character, health, *arguments, timeout=7, **options)
            except LocalCommandNotSubmitted:
                # The game never started binding. Keep the connection so the next
                # observation can attempt the current pawn through the normal path.
                return False
            except (TimeoutError, LocalCommandReplyUnavailable):
                if not scope:
                    raise

                def settled(state):
                    return (state.get(NATIVE_RESIDENT_HOST_STATUS) is True
                            and (state.get("state"), state.get("map"), state.get("save_scope")) == ("hosting", area, scope)
                            and state.get("sequence", 0) > sequence
                            and state.get("ack", {}).get("id") == options["command_id"])

                # Binding may already have assigned the save and placed the pawn.
                # Read the acknowledgement by command ID without executing it again.
                snapshot = await bridge.wait_for(settled, timeout=2, interval=.025)
                ack = snapshot["ack"]
                if ack["result"] != "accepted":
                    raise RuntimeError(ack["message"] or "The game declined the guest save binding")
                recovered_bind = ack["id"]
        elif self.resident_native_host:
            raise RuntimeError("The native Host requires an authenticated Unreal guest assignment")
        else:
            snapshot = await bridge.command("native-guest-bind", pawn, health, *arguments, timeout=7)

        scope = snapshot.get("native_guest_save_members", {}).get(pawn) or snapshot.get("native_guest_save", {})
        if (scope.get("state"), scope.get("pawn")) != ("bound", pawn):
            raise RuntimeError("The guest's independent native save could not be verified")
        if self.resident_native_host and (snapshot.get("state"), snapshot.get("map")) != ("hosting", area):
            raise RuntimeError("The native guest save receipt belongs to another host visit")
        if character in self.pending_guest_saves:
            if snapshot.get("native_guest_save_rebound", {}).get(character) != pawn:
                raise RuntimeError("The game did not rebind the retained guest inventory")
            self.queue_guest_save(character, pawn, game=snapshot)
        elif frame:
            proof = snapshot.get("native_guest_save_member_frames", {}).get(pawn) or snapshot.get("native_guest_save_frame", {})
            if (proof.get("state"), proof.get("slot"), proof.get("pawn")) != ("restored", frame["slot"], pawn):
                raise RuntimeError("The guest's exact persisted stock save generation could not be verified")
            details = {"role": role} if role else {}
            self.control.event("native_guest_save_restored", character_id=character, **details, **proof)
        self.last_game, self.last_seen = snapshot, time.monotonic()
        if recovered_bind:
            self.control.event("native_guest_bind_receipt_recovered", character_id=character, pawn=pawn,
                               command_id=recovered_bind)
        arrival = snapshot.get("ack", {}).get("message")
        if self.resident_native_host and arrival and arrival != "native guest save bound":
            self.control.event("native_guest_travel_arrival", character_id=character, pawn=pawn, map=area,
                               result=arrival)
        if self.resident_native_host and self.resident_wipe.draft:
            await self.resident_wipe.place_returning_guest(self, bridge, character, pawn, frame)
        return True

    async def observe(self, bridge: Bridge, transport) -> None:
        self.observe_host_frame(bridge.snapshot())
        party.add_player(self.party, "host")
        pawn = await self.enrolled_pawn(bridge, self.last_game.get("pawns", {}).get("guest"), transport)
        if not pawn and "guest" in self.last_game.get("pawns", {}) and self.enrollment:
            self.last_game["pawns"].pop("guest")
        bound_pawn = self.last_game.get("native_guest_save", {}).get("pawn")
        lease_active = self.guest and (self.guest["disconnected"] is None
                                       or time.monotonic() - self.guest["disconnected"] < DEFAULT_RECONNECT_GRACE)
        if self.native_guest and pawn and lease_active and bound_pawn == pawn["name"]:
            health = _pawn(self.last_game, "guest")["health"]
            if health is not None:
                self.native_guest_health = (self.guest["character_id"], bound_pawn, health)
            if self.guest["disconnected"] is not None:
                await self.retain_disconnected_guest(bridge, self.guest["guest_id"], self.guest["character_id"], bound_pawn)
        if (self.native_guest and pawn and lease_active and self.last_game.get("remote_clients") == 1
                and bound_pawn != pawn["name"]):
            saved_health = self.guest["restore"].get("health")
            if self.native_guest_health and self.native_guest_health[:2] == (self.guest["character_id"], pawn["name"]):
                saved_health = self.native_guest_health[2]
            health = "-" if saved_health is None else str(saved_health)
            self.native_pickup.invalidate()
            binding = None
            if self.exact_guest_binding and self.enrollment:
                binding = self.enrollment.assignments.get(self.guest["guest_id"])
                if binding is None:
                    raise RuntimeError("The authenticated native guest save scope is unavailable")
            try:
                if not await self.bind_guest_save(bridge, pawn["name"], self.guest["character_id"], self.guest["restore"],
                                                  health, binding=binding, near_host=not self.guest.get("entered")):
                    return
            except (OSError, RuntimeError, ValueError) as error:
                if not self.resident_native_host:
                    raise
                self.control.event("native_guest_attachment_failed", character_id=self.guest["character_id"],
                                   reason=str(error)[:256])
                await transport.abort_guest_route(self.guest["guest_id"])
                return
        if pawn and self.guest and pawn["name"] != self.guest_pawn:
            saved = self.guest["restore"]
            if self.resident_native_host:
                restored = None  # The current native lease adopts the stock SpawnPlayer placement.
            elif self.last_game["map"] == SLATE and self.dream_isolated(self.last_game):
                restored = await self.place_new_guest(bridge, pawn)
            elif saved.get("map") == self.last_game["map"]:
                restored = None
                try:
                    restored = await bridge.restore("guest", dict(saved, health=None) if self.native_guest else saved)
                except (RuntimeError, TimeoutError):
                    # The stock game can share the SaveGame object between players.
                    with contextlib.suppress(RuntimeError, TimeoutError):
                        restored = await bridge.restore("guest", dict(saved, health=None))
                    self.control.event("guest_restore_partial", character_id=self.guest["character_id"])
            else:
                restored = await self.place_new_guest(bridge, pawn)
            if restored:
                self.last_game = restored
                self.last_seen = time.monotonic()
            self.guest["restore"] = {}
            self.guest["entered"] = True
            self.guest_pawn = pawn["name"]
            self.awaiting_zone_guest = None
            self.expired_characters.discard(self.guest["character_id"])
            party.add_player(self.party, self.guest["character_id"])
            self.control.event("guest_pawn_ready", character_id=self.guest["character_id"], pawn=self.guest_pawn)
        if self.guest and self.guest["disconnected"] is not None:
            expired = time.monotonic() - self.guest["disconnected"] >= DEFAULT_RECONNECT_GRACE
            if expired and self.last_game.get("remote_clients") == 0:
                expired_guest = self.guest
                guest_id = expired_guest["guest_id"]
                can_retire = True
                if self.enrollment:
                    reservation = self.enrollment.pending
                    if reservation and reservation.guest_id == guest_id:
                        self.enrollment.cancel(reservation.id)
                    if guest_id in self.enrollment.assignments:
                        can_retire = self.enrollment.retire(guest_id, self.last_game).state == "released"
                    else:
                        try:
                            census = _census(self.last_game)
                        except ValueError:
                            can_retire = False
                        else:
                            can_retire = not census.connections
                if can_retire:
                    self.report_guest_runtime_retired(guest_id)
                    await transport.release_guest(guest_id)
                    character = expired_guest["character_id"]
                    self.expired_characters.add(character)
                    self.guest = None
                    self.guest_pawn = None
                    self.awaiting_zone_guest = None
        if self.native_guest and pawn and self.guest and self.guest_pawn == pawn["name"]:
            position = _pawn(self.last_game, "guest")
            if position and all(axis is not None for axis in position["location"]):
                self.native_guest_position = (self.guest["character_id"], pawn["name"], position, self.last_seen)

    async def service_requests(self, bridge: Bridge, transport) -> None:
        resident_native = self.last_game.get(NATIVE_RESIDENT_HOST_STATUS) is True
        if self.native_checkpoint_unsafe and not (resident_native and self._resident_transport_owns_checkpoint()):
            self.stopping = True
        for path, request in self.control.requests():
            if self.stopping or self.native_checkpoint_unsafe:
                if self.stopping:
                    reason = "native_checkpoint_unsafe" if self.native_checkpoint_unsafe else "host_stopping"
                else:
                    reason = "native_transaction_busy"
                self.control.respond(path, False, error=reason)
                continue
            action = request.get("action")
            try:
                if resident_native and action not in {
                    "invite", "refresh-invite", "leave-session", "checkpoint", "stop",
                }:
                    raise ValueError("This action has no native Host worker route")
                if action == "invite":
                    result = self.invite(request)
                elif action == "refresh-invite":
                    result = self.refresh_invitation(request)
                elif action == "native-return-to-rest":
                    if request.get("target") is not None:
                        raise ValueError("The terminal dream uses the original saved rest location")
                    result = await self.terminal_dream_return(bridge, transport)
                    success = result.pop("ok")
                    self.control.respond(path, success, **result)
                    continue
                elif action == "native-dream-nothing-position" and self.fixtures:
                    if not self.dream_isolated(self.last_game, destination=NOTHING):
                        raise ValueError("Enter the qualified terminal dream first")
                    alias, binding = self.role_pawn(request.get("target") or "guest")
                    pawn = binding.pawn if binding else self.last_game.get("pawns", {}).get(alias, {}).get("name")
                    distance = request.get("exit_position")
                    if not pawn or alias == "local" or distance not in ("near", "far"):
                        raise ValueError("Choose an enrolled guest and a terminal fixture distance")
                    self.last_game = await bridge.command(action, pawn, distance, timeout=5)
                    self.last_seen = time.monotonic()
                    result = {"pawn": pawn, "distance": distance}
                elif action == "native-pickup-spawn" and self.native_guest and self.fixtures:
                    result = await self.native_pickup.spawn(self, bridge)
                elif action == native_loose_pickup.CLAIM:
                    result = await native_loose_pickup.claim(self, bridge, "host", request.get("target"),
                                                           request.get("operation_id") or path.stem)
                elif action == native_loose_pickup.EXPIRE_FIXTURE and self.fixtures:
                    result = await native_loose_pickup.expire_fixture(self, bridge, request.get("target"))
                elif action == native_loose_pickup.APPROACH and self.fixtures:
                    role, _, selected = (request.get("target") or "").partition("@")
                    actor = native_loose_pickup.target_path(selected)
                    character = self.roles().get(role)
                    pawn = native_loot._scope(self, character) if character else None
                    if not actor or not pawn:
                        raise party.RuleError("loose_pickup_fixture_scope_unavailable")
                    self.last_game = await bridge.command(action, actor, pawn, timeout=5)
                    self.last_seen = time.monotonic()
                    result = {"actor": actor, "pawn": pawn}
                elif action in (native_loose_pickup.FIXTURE, native_loose_pickup.NEARBY_FIXTURE) and self.fixtures:
                    actor = native_loose_pickup.target_path(request.get("target"))
                    if not actor:
                        raise party.RuleError("loose_pickup_fixture_scope_unavailable")
                    self.last_game = await bridge.command(action, actor, timeout=5)
                    self.last_seen = time.monotonic()
                    result = {"actor": actor}
                elif action == native_authored_pickup.GOLD_BAG_FIXTURE and self.fixtures:
                    snapshot = await bridge.command(action, timeout=5)
                    bag = native_authored_pickup._displayed(snapshot, native_authored_pickup.GOLD_BAG)
                    if bag.get("state") != "available":
                        raise RuntimeError("The stock Golden Bag pickup step did not open the bag")
                    self.last_game, self.last_seen = snapshot, time.monotonic()
                    result = {"native_gold_bag": bag}
                elif action == native_authored_pickup.ACTION:
                    result = await native_authored_pickup.claim(self, bridge, "host", request.get("target"),
                                                               request.get("operation_id") or path.stem)
                elif action in native_dust_cabinet.FIXTURES and self.fixtures:
                    result = await native_dust_cabinet.open_fixture(self, bridge, action)
                elif action in native_dust_cabinet.GUEST_APPROACHES and self.fixtures:
                    result = await native_dust_cabinet.approach_guest(self, bridge, action, request.get("target"))
                elif action == native_savlo_locker.FIXTURE and self.fixtures:
                    result = await native_savlo_locker.press_fixture(self, bridge)
                elif action in native_authored_pickup.FIXTURE_ENTRIES and self.fixtures:
                    source = native_authored_pickup.select_source(self.last_game.get("map"), request.get("pickup_source"))
                    self.last_game = await bridge.command(action, source, timeout=5)
                    result = native_authored_pickup.fixture_proof(self.last_game, source, native_authored_pickup.FIXTURE_ENTRIES[action])
                elif action == native_authored_pickup.APPROACH and self.fixtures:
                    source = native_authored_pickup.select_source(self.last_game.get("map"), request.get("pickup_source"))
                    character = self.roles().get(request.get("target") or "guest")
                    pawn = native_inventory_death.owner_pawns(self).get(character)
                    if not pawn:
                        raise ValueError("Choose an enrolled participant for the placed pickup fixture")
                    self.last_game = await bridge.command(action, pawn, source, timeout=5)
                    self.last_seen = time.monotonic()
                    result = {"pawn": pawn, "actor": native_authored_pickup.SOURCES[source][1]}
                elif action in (native_borough_barter.CRAFT_APPROACH, native_borough_barter.CRAFT_SCRAP_FIXTURE) and self.fixtures:
                    character = self.roles().get("guest")
                    members = self.native_recipients()
                    guest = members.get(character, {})
                    if (self.last_game.get("map") != native_borough_barter.OBSERVATORY or len(members) != 1
                            or not guest.get("connected") or self.party["players"][character]["downed"]):
                        raise ValueError("Choose the exact standing guest in the Observatory workbench fixture")
                    if action == native_borough_barter.CRAFT_SCRAP_FIXTURE:
                        try:
                            self.last_game = await bridge.command(action, guest["pawn"], timeout=5)
                        except (RuntimeError, TimeoutError) as error:
                            if not str(error).startswith(("borough_barter_refused_", "crafting_scrap_fixture_")):
                                self.native_checkpoint_unsafe = True
                                self.stopping = True
                            raise
                        self.last_seen = time.monotonic()
                        result = {"pawn": guest["pawn"]}
                    else:
                        moved = await bridge.restore("guest", {"location": [-5796.37, 539.75, 265.0]})
                        pawn = moved.get("pawns", {}).get("guest", {})
                        location = pawn.get("location")
                        if (pawn.get("name") != guest["pawn"] or not location
                                or math.dist(location, (-5796.37, 669.75, 150.0)) > 220):
                            raise RuntimeError("The workbench fixture could not verify the guest placement")
                        result = {"pawn": pawn["name"], "location": location}
                elif action == "native-interaction-fixture":
                    self.last_game = await bridge.command(action, timeout=5)
                    result = {"native_interaction_fixture": True}
                elif action == native_guest_drop_projection.FIXTURE and self.fixtures:
                    proof = await self.stack_drop_projection.fixture_host(self, bridge, request.get("target"))
                    result = {native_guest_drop_projection.KEY: proof}
                elif action == native_world_loot.FIXTURE and self.fixtures:
                    self.last_game = await self.world_loot.fixture(bridge, self.last_game, request.get("target"))
                    self.last_seen = time.monotonic()
                    result = {native_world_loot.KEY: self.last_game.get(native_world_loot.KEY, {})}
                elif action == native_world_loot.APPROACH and self.fixtures:
                    role, _, identity = (request.get("target") or "").partition("@")
                    character = self.roles().get(role)
                    pawn = native_loot._scope(self, character)
                    manual_drop = self.last_game.get(native_guest_drop_projection.KEY, {}).get("drop_id")
                    if not pawn or (identity not in self.last_game.get(native_world_loot.KEY, {}) and identity != manual_drop):
                        raise party.RuleError("world_loot_fixture_scope_unavailable")
                    self.last_game = await bridge.command(action, identity, pawn, timeout=5)
                    self.last_seen = time.monotonic()
                    result = {native_world_loot.KEY: self.last_game.get(native_world_loot.KEY, {})}
                elif action == native_mushrooms.LOCATE and self.fixtures:
                    self.last_game = await bridge.command(action, timeout=6)
                    self.last_seen = time.monotonic()
                    result = {native_mushrooms.KEY: self.last_game.get(native_mushrooms.KEY, {})}
                elif action == native_prop_carry.FIXTURE and self.fixtures:
                    mode, _, target = (request.get("target") or "").partition("@")
                    if mode in {"approach", "approach-placed"}:
                        target = native_loot._scope(self, self.roles().get(target))
                    if mode not in {"spawn", "approach", "approach-placed", "select", "sample", "tip"} or not target:
                        raise party.RuleError("native_prop_carry_fixture_unavailable")
                    self.last_game = await bridge.command(action, mode, target, timeout=6)
                    self.last_seen = time.monotonic()
                    result = {native_prop_carry.FIXTURE: self.last_game.get(native_prop_carry.FIXTURE, {})}
                    if mode == "sample":
                        result["sample"] = self.last_game["ack"]["message"]
                elif action in (native_mushrooms.APPROACH, native_mushrooms.HARVEST) and self.fixtures:
                    role, _, identity = (request.get("target") or "").partition("@")
                    pawn = native_loot._scope(self, self.roles().get(role))
                    row = self.last_game.get(native_mushrooms.KEY, {}).get(identity)
                    if not row or not pawn or (action == native_mushrooms.HARVEST and role != "host"):
                        raise party.RuleError("native_mushroom_fixture_scope_unavailable")
                    self.last_game = await bridge.command(action, row["patch"], row["patch_guid"], pawn, timeout=6)
                    self.last_seen = time.monotonic()
                    result = {native_mushrooms.KEY: self.last_game.get(native_mushrooms.KEY, {})}
                elif action in (native_host_stack_drop.FIXTURE, native_host_stack_drop.CLOSE_FIXTURE) and self.fixtures:
                    result = await native_host_stack_drop.fixture(self, bridge, action, request.get("target"))
                elif action == native_kill_volume.FIXTURE and self.fixtures:
                    result = await native_kill_volume.fixture(self, bridge, request.get("target"))
                elif (action == "native-finite-shop-approach" and self.fixtures
                      and self.last_game.get("map") in native_finite_shop.MERCHANTS):
                    character = self.roles().get(request.get("target") or "guest")
                    if character == "host" and self.last_game["map"] == native_finite_shop.SCIENTIST_SHOP:
                        pawn = self.last_game.get("pawns", {}).get("local", {}).get("name")
                    else:
                        member = self.native_recipients().get(character)
                        pawn = member["pawn"] if member and member["connected"] else None
                    if not pawn:
                        raise ValueError("Choose an enrolled participant at the qualified merchant")
                    self.last_game = await bridge.command(action, pawn, timeout=5)
                    self.last_seen = time.monotonic()
                    result = {"pawn": pawn, "actor": native_finite_shop.MERCHANTS[self.last_game["map"]]}
                elif (action == "native-finite-shop-wallet-fixture" and self.fixtures
                      and self.last_game.get("map") in native_finite_shop.MERCHANTS):
                    amount = request.get("amount")
                    area = self.last_game["map"]
                    if type(amount) is not int or not 0 <= amount <= 100_000:
                        raise ValueError("Choose a staged stock wallet balance from zero to 100000")
                    snapshot = await bridge.command("wallet-set", str(amount), timeout=4)
                    if snapshot.get("native_wallet") != amount or snapshot.get("map") != area:
                        raise RuntimeError("The exact staged canonical wallet update did not verify")
                    self.last_game, self.last_seen = snapshot, time.monotonic()
                    candidate = party.load_party(self.party)
                    candidate["economy"].update(wallet=amount, native_wallet_active=True)
                    result = {"wallet": amount, "revision": await self.checkpoint_native(bridge, candidate)}
                    self.party = candidate
                elif action in native_finite_shop.ACTIONS:
                    result = await native_finite_shop.perform(self, bridge, "host", action, request.get("target"),
                                                              request.get("operation_id") or path.stem)
                elif action in native_guest_npc.HOST_ACTIONS:
                    result = await native_guest_npc.host_fixture(self, bridge, action, request.get("target"))
                elif action == native_enemy_loot.BANK:
                    result = await native_enemy_loot.bank(self, bridge, request.get("target"))
                elif action == native_stock_enemy_drops.FIXTURE and self.fixtures:
                    self.last_game, result = await native_stock_enemy_drops.escrow_fixture(bridge, self.last_game, request.get("target"))
                    self.last_seen = time.monotonic()
                elif action == native_stock_enemy_drops.BROKER_KEY_FIXTURE and self.fixtures:
                    self.last_game = await bridge.command(action, timeout=4)
                    self.last_seen = time.monotonic()
                    result = {"map": self.last_game["map"]}
                elif action == native_enemy_loot.APPROACH:
                    result = await native_enemy_loot.approach(self, bridge, request.get("target"))
                elif action == native_stock_enemy_drops.CLAIM:
                    result = await native_stock_enemy_drops.claim(self, bridge, "host", request.get("target"),
                                                                  request.get("operation_id") or path.stem)
                elif action == native_enemy_loot.CLAIM:
                    result = await native_enemy_loot.claim(self, bridge, "host", request.get("target"),
                                                          request.get("operation_id") or path.stem)
                elif action == native_enemy_shells.FIXTURE and self.fixtures:
                    self.last_game, proof = await native_enemy_shells.fixture(
                        bridge, self.last_game, self.zone_epoch, request.get("target"),
                    )
                    self.last_seen = time.monotonic()
                    result = {"native_enemy_shell_fixture": proof}
                elif action == "native-campaign-npc-approach" and self.native_guest and self.fixtures:
                    target, mode = request.get("target"), request.get("amount")
                    area = self.last_game.get("map")
                    authority = self.last_game.get("native_campaign_npc", {})
                    if (area not in (CROSSROADS, DEAD_BRIDGE) or not isinstance(target, str)
                            or (area == DEAD_BRIDGE and not target.startswith("NPC_Zomb_01_C "))
                            or (mode != 2 and target not in authority.get("members", []))):
                        raise ValueError("Choose an exact observed stock encounter enemy")
                    if mode is not None and (type(mode) is not int or mode not in (1, 2)):
                        raise ValueError("Choose a stock encounter fixture action")
                    if mode == 1 and (area != CROSSROADS or not target.startswith("NPC_Flayer_C ")):
                        raise ValueError("Choose an exact observed Flayer for the stock projectile fixture")
                    arguments = (target,)
                    if mode == 2:
                        prior = self.last_game.get("native_campaign_npc_approach", {})
                        if area != DEAD_BRIDGE or (prior.get("map"), prior.get("member")) != (area, target):
                            raise ValueError("The stock Dead Bridge approach return is unavailable")
                        arguments = (target, "return")
                    elif mode == 1:
                        guest = self.last_game.get("pawns", {}).get("guest", {}).get("name")
                        weapon = self.last_game.get("native_guest_equipped_weapons", {}).get(guest, {})
                        guid = weapon.get("guid")
                        if weapon.get("kind") != "light-pistol" or not native_gold.valid_guid(guid):
                            raise ValueError("The exact guest must have a verified stock Light Pistol equipped")
                        arguments = (target, "projectile", guid)
                    self.last_game = await bridge.command(action, *arguments, timeout=6)
                    self.last_seen = time.monotonic()
                    if mode == 2:
                        if self.last_game.get("map") != area:
                            raise RuntimeError("The stock encounter return left its original world")
                        key = "native_campaign_npc_return"
                        pawns = self.last_game.get("pawns", {})
                        proof = {role: {field: pawns.get(role, {}).get(field) for field in ("name", "location")}
                                 for role in ("local", "guest")}
                    elif mode == 1:
                        key = "native_campaign_flayer_shot_aim"
                        proof = self.last_game.get(key, {})
                        guest = self.last_game.get("pawns", {}).get("guest", {}).get("name")
                        if not guest or (proof.get("map"), proof.get("victim"), proof.get("shooter"), proof.get("state")) != (
                                CROSSROADS, target, guest, "armed"):
                            self.stopping = True
                            raise RuntimeError("The stock Flayer shooting ticket did not verify its exact actor and guest")
                    else:
                        key = "native_campaign_npc_approach"
                        proof = self.last_game.get(key, {})
                        if (proof.get("member"), proof.get("map")) != (target, area):
                            raise RuntimeError("The stock enemy approach did not verify both exact pawns")
                    result = {key: proof}
                elif action == "native-campaign-npc-refresh" and self.native_guest and self.native_zones and self.fixtures:
                    mode = request.get("target")
                    if self.last_game.get("map") != CROSSROADS or mode not in ("inspect", "refresh"):
                        raise ValueError("Choose inspect or refresh for the stock CrossRoads director")
                    self.last_game = await bridge.command(action, mode, timeout=8)
                    self.last_seen = time.monotonic()
                    proof = self.last_game.get("native_campaign_npc_refresh", {})
                    if (proof.get("map"), proof.get("mode")) != (CROSSROADS, mode):
                        raise RuntimeError("The stock CrossRoads director did not return a matching receipt")
                    result = {"native_campaign_npc_refresh": proof}
                elif action == "native-guest-mre-fixture" and self.guest_mre and self.fixtures:
                    alias = request.get("target") or "guest"
                    owner = self.native_recipients().get(self.roles().get(alias))
                    if not owner or not owner["connected"]:
                        raise ValueError("Choose an exact connected guest for the staged MRE baseline")
                    area, pawn = self.last_game.get("map"), owner["pawn"]
                    try:
                        self.last_game = await bridge.command(action, pawn, timeout=6)
                    except RuntimeError as error:
                        if not str(error).startswith("guest_mre_refused_"):
                            self.native_checkpoint_unsafe = self.stopping = True
                        raise
                    self.last_seen = time.monotonic()
                    proof = self.last_game.get("native_guest_mre_fixture", {})
                    if (self.last_game.get("map"), proof.get("map"), proof.get("pawn")) != (area, area, pawn):
                        self.native_checkpoint_unsafe = self.stopping = True
                        raise RuntimeError("The staged MRE baseline did not verify its exact detached recipient")
                    result = {"native_guest_mre_fixture": proof}
                elif action == "native-guest-sickness-fixture" and self.guest_sickness and self.fixtures:
                    alias, amount = request.get("target") or "guest", request.get("amount")
                    owner = self.native_recipients().get(self.roles().get(alias))
                    if not owner or not owner["connected"] or type(amount) is not int or not -120 <= amount <= 120 or amount == 0:
                        raise ValueError("Choose a connected guest and a nonzero signed stock dose from -120 to 120")
                    pawn = owner["pawn"]
                    try:
                        self.last_game = await bridge.command(action, pawn, str(amount), timeout=6)
                    except RuntimeError as error:
                        if "mutation_unverified_" in str(error):
                            self.native_checkpoint_unsafe = True
                        raise
                    self.last_seen = time.monotonic()
                    receipt = self.last_game.get("native_guest_sickness_fixture", {})
                    proof = self.last_game.get("native_guest_sickness", {}).get(pawn, {})
                    if (receipt.get("map"), receipt.get("pawn"), receipt.get("amount"), receipt.get("state")) != (
                        self.last_game.get("map"), pawn, amount, "stock_infection_verified"
                    ) or not proof.get("infect_writes"):
                        self.native_checkpoint_unsafe = True
                        raise RuntimeError("The stock sickness action did not verify the detached recipient")
                    result = {"native_guest_sickness_fixture": receipt, "native_guest_sickness": proof}
                elif action in ("native-enemy-loot-watch", "native-enemy-loot-clear", "native-bandit-aim-fixture") and self.native_guest and self.fixtures:
                    target = request.get("target")
                    character = self.roles().get("guest")
                    encounter = native_enemy_loot.BY_MAP.get(self.last_game.get("map"))
                    if (action == "native-bandit-aim-fixture" and self.native_dead_bridge_enemy_loot
                            and encounter and target in encounter.actors
                            and self.party["players"].get(character, {}).get("downed") is True):
                        owner = self.native_recipients().get(character, {})
                        if not owner.get("connected") or not owner.get("pawn") or self.transitioning or self.party["wipe"]:
                            raise ValueError("Choose the exact enrolled downed guest in the current Dead Bridge visit")
                        self.last_game = await bridge.command("native-cqc-revive-approach", target, owner["pawn"], timeout=5)
                        self.last_seen = time.monotonic()
                        result = {"native_cqc_revive_approach": {"map": encounter.map, "pawn": owner["pawn"]}}
                        self.control.respond(path, True, **result)
                        continue
                    if action in ("native-enemy-loot-watch", "native-bandit-aim-fixture"):
                        bandit = native_enemy_loot.watch_target(self.last_game, target)
                        if not bandit:
                            raise ValueError("Choose the exact staged stock enemy")
                        arguments = (bandit,)
                    else:
                        arguments = ()
                    self.last_game = await bridge.command(action, *arguments, timeout=5)
                    self.last_seen = time.monotonic()
                    result = {"native_enemy_loot": native_enemy_loot.source_for(self.last_game, target)}
                    if action == "native-bandit-aim-fixture":
                        result["native_bandit_aim"] = self.last_game.get("native_bandit_aim", {})
                elif action == "native-bandit-shot-fixture" and self.native_guest and self.fixtures:
                    target = request.get("target")
                    bandit, separator, guid = target.rpartition("|") if isinstance(target, str) else ("", "", "")
                    watched = native_enemy_loot.source_for(self.last_game, bandit)
                    character = self.roles().get("guest")
                    if (not separator or not character or watched.get("bandit") != bandit
                            or native_enemy_loot.watch_target(self.last_game, bandit) != bandit):
                        raise ValueError("Choose the watched staged enemy and exact guest weapon")
                    result = await native_guest_weapon.perform(self, bridge, character, request.get("operation_id") or path.stem,
                                                               "native-guest-weapon-fire", guid, bandit_fixture=bandit)
                elif action == "native-shop-approach" and self.native_guest and self.fixtures:
                    target = request.get("target")
                    shop = next((entry for entry in self.last_game.get("native_shops", [])
                                 if entry["id"] == target and entry["state"] in ("ok", "partial")), None)
                    if (not shop or target not in STAGED_SHOPS or self.last_game.get("map") != MAP
                            or any(axis is None for axis in shop["location"])):
                        raise ValueError("The staged stock merchant is unavailable")
                    x, y, z = shop["location"]
                    for dx, dy in ((130, 0), (-130, 0), (0, 130), (0, -130)):
                        try:
                            await bridge.restore("guest", {"location": [x + dx, y + dy, z + 20]})
                            break
                        except (RuntimeError, TimeoutError):
                            continue
                    else:
                        raise RuntimeError("No safe position near the staged merchant")
                    result = {"near_native_shop": target}
                elif action == "native-weapon-roundtrip" and self.native_guest and self.fixtures and self.guest_pawn:
                    snapshot = await bridge.command(action, self.guest_pawn, timeout=4)
                    proof = snapshot.get("native_weapon_roundtrip") or {}
                    if proof.get("state") != "verified":
                        raise RuntimeError("Native weapon round-trip did not verify its typed payload")
                    result = {"native_weapon_roundtrip": proof}
                elif action == "native-inventory-list":
                    character = self.roles().get(request.get("target") or "host")
                    offset = request.get("amount")
                    result = await native_inventory.inspect(self, bridge, character, 0 if offset is None else offset)
                elif action == native_stash.LIST:
                    result = await native_stash.inspect(self, bridge, "host", request.get("target"))
                elif action == native_stash.MOVE:
                    async with self.smg_holds.lock if self.smg_holds is not None else contextlib.nullcontext():
                        result = await native_stash.move(self, bridge, "host", request.get("target"),
                                                        request.get("operation_id") or path.stem)
                elif action in {"native-stash-approach-fixture", "native-stash-setting-fixture"} and self.fixtures:
                    target = request.get("target") or ""
                    if action == "native-stash-approach-fixture":
                        role, _, site = target.partition("@")
                        character = self.roles().get(role)
                        pawn = native_loot._scope(self, character)
                        if not pawn or site not in self.last_game.get(native_stash.SITES, {}):
                            raise party.RuleError("native_stash_fixture_unavailable")
                        arguments = (pawn, site)
                    else:
                        if target not in {"0", "1"}:
                            raise party.RuleError("native_stash_fixture_unavailable")
                        arguments = (target,)
                    self.last_game = await bridge.command(action, *arguments, timeout=5)
                    self.last_seen = time.monotonic()
                    result = {native_stash.SETTING: self.last_game.get(native_stash.SETTING)}
                elif action == native_guest_stack_drop.ACTION:
                    character = self.roles().get(request.get("target") or "guest")
                    result = await native_guest_stack_drop.perform(self, bridge, character, request.get("item_guid"),
                                                                   request.get("amount"))
                elif action in (native_guest_drop.HOST_DROP, native_guest_drop.HOST_RECLAIM):
                    operation = native_guest_drop.DROP if action == native_guest_drop.HOST_DROP else native_guest_drop.RECLAIM
                    async with self.smg_holds.lock if self.smg_holds is not None else contextlib.nullcontext():
                        result = await native_guest_drop.perform(self, bridge, "host", operation,
                                                                request.get("target"), request.get("operation_id") or path.stem)
                elif action in native_guest_drop.ACTIONS and self.fixtures:
                    character = self.roles().get("guest")
                    async with self.smg_holds.lock if self.smg_holds is not None else contextlib.nullcontext():
                        result = await native_guest_drop.perform(self, bridge, character, action, request.get("target"),
                                                                request.get("operation_id") or path.stem)
                elif action == "native-wipe-inventory-fixture":
                    character = self.roles().get(request.get("target") or "guest")
                    result = await native_inventory_death.probe(self, bridge, character, request.get("item_guid"))
                elif action == "native-wipe-items":
                    result = native_inventory_death.items(self, "host", request.get("target"))
                elif action == "native-wipe-view-key-fixture" and self.wipe_view and self.fixtures:
                    self.last_game = await self.wipe_view.fixture(action, request.get("target"))
                    self.last_seen = time.monotonic()
                    result = {"native_wipe_view": self.last_game.get("native_wipe_view", {})}
                elif action == native_resident_bags.RECOVER:
                    recover = self.resident_bags.recover if self.resident_native_host else native_inventory_death.recover
                    result = await recover(self, bridge, "host", request.get("target"),
                                           request.get("operation_id") or path.stem)
                elif action == "native-bag-projection-fixture" and self.fixtures:
                    snapshot = await bridge.command(action, request.get("target") or "", timeout=5)
                    result = {"native_bag_projection_interaction": snapshot.get("native_bag_projection_interaction", {})}
                elif action == native_guest_armor.DISGUISE_PROBE and self.native_guest and self.fixtures:
                    character = self.roles().get(request.get("target") or "guest")
                    owner = self.native_recipients().get(character)
                    pawn = owner.get("pawn") if owner and owner.get("connected") else None
                    if not pawn or self.last_game.get("map") != DEAD_BRIDGE or self.transitioning or self.stopping:
                        raise ValueError("Choose an active stock guest in Dead Bridge")
                    snapshot = await bridge.command(action, pawn, timeout=5)
                    proof = snapshot.get("native_guest_disguise", {})
                    if (proof.get("map"), proof.get("pawn")) != (DEAD_BRIDGE, pawn):
                        raise RuntimeError("The stock disguise report did not verify the enrolled guest")
                    result = {"native_guest_disguise": proof}
                elif action == native_guest_armor.FIXTURE and self.native_guest and self.fixtures:
                    character = self.roles().get(request.get("target") or "guest")
                    guid = request.get("item_guid") or uuid.uuid4().hex.upper()
                    result = await native_guest_armor.perform(self, bridge, character, request.get("operation_id") or path.stem,
                                                              action, guid, seed_kind=request.get("kind"))
                elif action in (native_guest_melee.EQUIP, native_guest_melee.CANARY, native_guest_melee.DAMAGE,
                                 native_guest_melee.AIM_FIXTURE) and self.fixtures:
                    character = self.roles().get(request.get("target") or "guest")
                    result = await native_guest_melee.perform(self, bridge, action, character, request.get("item_guid"),
                                                              request.get("operation_id") or path.stem,
                                                              fixture_lane=request.get("amount"))
                elif action in ("native-guest-weapon-seed", "native-guest-weapon-seed-ammo",
                                 "native-guest-weapon-seed-light-pistol") and self.native_guest and self.fixtures:
                    character = self.roles().get(request.get("target") or "guest")
                    guid = request.get("item_guid") or uuid.uuid4().hex.upper()
                    pistol = action == "native-guest-weapon-seed-light-pistol"
                    kind = "light-pistol" if pistol else request.get("kind")
                    result = await native_guest_weapon.perform(self, bridge, character, request.get("operation_id") or path.stem,
                                                               "native-guest-weapon-seed" if pistol else action, guid,
                                                               seed_kind=kind)
                elif action in ("native-loot-inspect", "native-loot-open", "native-loot-approach",
                                "native-loot-seed", "native-loot-claim"):
                    operation = action.removeprefix("native-loot-")
                    character, target = "host", request.get("target")
                    if operation in ("seed", "approach"):
                        role, target = native_loot.fixture_selection(target, self.last_game.get("map"))
                        character = self.roles().get(role)
                    elif operation != "claim" and target is None:
                        target = native_loot.default_crate(self.last_game.get("map"))
                    result = await native_loot.perform(self, bridge, character, operation, target,
                                                       request.get("operation_id") or path.stem, defer_save=True)
                elif action == "native-loot-open-fixture" and self.fixtures:
                    role, crate = native_loot.fixture_selection(request.get("target"), self.last_game.get("map"))
                    character = self.roles().get(role)
                    result = await native_loot.perform(self, bridge, character, "open", crate,
                                                       request.get("operation_id") or path.stem, fixture_nonempty=True)
                elif action == native_loot.CRATE_DIAGNOSTIC and self.native_loot_input:
                    result = await native_loot.crate_diagnostic(bridge, self.last_game, request.get("target"))
                elif action == "native-loot-crate-fixture" and self.native_loot_input and self.fixtures:
                    area = self.last_game.get("map")
                    crate = request.get("target") or native_loot.default_crate(area)
                    if not area or native_loot.crate_area(crate) != area:
                        raise ValueError("Select an exact authored crate on the current map")
                    self.last_game = await bridge.command(action, crate, timeout=5)
                    self.last_seen = time.monotonic()
                    result = {"native_loot_crate_interaction": self.last_game.get("native_loot_crate_interaction", {})}
                elif action == "native-loot-replenishment-fixture" and self.native_loot_input and self.fixtures:
                    area, crate = self.last_game.get("map"), request.get("target")
                    if not crate or native_loot.CRATES.get(crate) != area:
                        raise ValueError("Select an exact authored crate on the current map")
                    snapshot = await bridge.command(action, crate, timeout=5)
                    proof = snapshot.get("native_loot_replenishment_fixture", {})
                    if (proof.get("map"), proof.get("crate")) != (area, crate):
                        raise RuntimeError("Stock daily loot update did not verify")
                    self.last_game, self.last_seen = snapshot, time.monotonic()
                    result = {"native_loot_replenishment_fixture": proof}
                elif action == native_loot.ELECTRONIC_POWER_FIXTURE and self.native_loot_input and self.fixtures:
                    crate = request.get("target")
                    if not isinstance(crate, str) or native_loot.CRATES.get(crate) != self.last_game.get("map"):
                        raise party.RuleError("Select an exact electronic locker on the current map")
                    self.last_game = await bridge.command(action, crate, timeout=5)
                    self.last_seen = time.monotonic()
                    result = {"actor": crate}
                elif action == "native-loot-vehicle-pry-fixture" and self.native_loot_input and self.fixtures:
                    crate = request.get("target")
                    if not isinstance(crate, str) or self.last_game.get(native_loot.VEHICLE_LOCKS, {}).get(crate) is not True:
                        raise party.RuleError("Select a locked stock container on the current map")
                    snapshot = await bridge.command(action, crate, timeout=5)
                    locked = native_loot.pry_defers_unlock(crate)
                    if snapshot.get(native_loot.VEHICLE_LOCKS, {}).get(crate) is not locked:
                        raise RuntimeError("The stock container pry did not report the expected latch state")
                    self.last_game, self.last_seen = snapshot, time.monotonic()
                    result = {native_loot.VEHICLE_LOCKS: {crate: locked}}
                elif action == "native-standing-fuel-tank-tip-fixture" and self.fixtures:
                    requested = request.get("target")
                    mode, separator, target = requested.partition("@") if isinstance(requested, str) else ("", "", "")
                    if not separator or mode not in ("prepare", "tip") or target not in self.last_game.get("native_standing_fuel_tanks", {}):
                        raise party.RuleError("native_standing_fuel_tank_fixture_unavailable")
                    self.last_game = await bridge.command(action, target, mode, timeout=4)
                    self.last_seen = time.monotonic()
                    result = {"native_standing_fuel_tanks": self.last_game["native_standing_fuel_tanks"]}
                elif action == native_lantern.FIXTURE and self.fixtures:
                    target = request.get("target")
                    if target not in ("toggle", "ignite", "impulse") or native_lantern.KEY not in self.last_game:
                        raise party.RuleError("native_observatory_lantern_fixture_unavailable")
                    self.last_game = await bridge.command(action, target, timeout=4)
                    self.last_seen = time.monotonic()
                    result = {native_lantern.KEY: self.last_game[native_lantern.KEY]}
                elif action == native_stock_door.FIXTURE and self.fixtures:
                    actor = request.get("target")
                    if not isinstance(actor, str) or actor not in self.last_game.get(native_stock_door.KEY, {}):
                        raise ValueError("Select an exact stock door in the current world")
                    self.last_game = await bridge.command(action, "pry", actor, timeout=4)
                    self.last_seen = time.monotonic()
                    result = {"actor": actor}
                elif action == native_stock_door.STAGE_FIXTURE and self.fixtures:
                    result = await native_stock_door.stage(self, bridge, request.get("target"), request.get("amount"))
                elif action == native_stock_door.TRACE_FIXTURE and self.fixtures:
                    self.last_game, result = await native_stock_door.trace_fixture(bridge, self.last_game, request.get("target"))
                    self.last_seen = time.monotonic()
                elif action in ("native-quest-catalog", "native-quest-list"):
                    catalog = await self.read_quest_catalog(bridge)
                    result = {"native_quest_catalog": catalog} if action == "native-quest-catalog" else {
                        "native_quest_page": native_quest_catalog.page(catalog, request.get("target"))}
                elif action in ("native-quest-start", "native-quest-turnin"):
                    result = await native_quest.action(self, bridge, "host", action, request.get("target"))
                elif action == native_subway_valve.PREFLIGHT:
                    result = await native_subway_valve.preflight(self, bridge, "host", request.get("target"))
                elif action == native_subway_valve.ACTIVATE:
                    result = await native_subway_valve.activate(self, bridge, "host", request.get("target"))
                elif action == native_subway_valve.XP_FIXTURE and self.fixtures:
                    result = await native_subway_valve.board_action(self, bridge, "host", action)
                elif action in (native_subway_valve.APPROACH, native_subway_valve.POSITION, native_subway_valve.PRESS) and self.fixtures:
                    character = self.roles().get(request.get("target") or "host")
                    result = await native_subway_valve.fixture(self, bridge, character, action)
                elif action == native_wire_quest.PREFLIGHT:
                    if request.get("target") is not None:
                        raise party.RuleError("native_wire_quest_has_fixed_board")
                    result = await native_wire_quest.preflight(self, bridge, "host")
                elif action == native_turret_photo.PREFLIGHT:
                    if request.get("target") is not None:
                        raise party.RuleError("native_turret_photo_has_fixed_board")
                    result = await native_turret_photo.preflight(self, bridge, "host")
                elif action == native_turret_photo.CAPTURE:
                    result = await native_turret_photo.advance(self, bridge, "host", action, request.get("target"))
                elif action == native_turret_photo.CAPTURE_FIXTURE and self.fixtures:
                    actor = self.roles().get("guest")
                    result = await native_turret_photo.advance(self, bridge, actor, action, request.get("target"))
                elif action == native_turret_photo.HOST_AIM_FIXTURE:
                    result = await native_turret_photo.aim_host_fixture(self, bridge, request.get("target"))
                elif action == native_turret_photo.HOST_EQUIP_FIXTURE and self.host_camera_input and self.fixtures:
                    pawn = native_turret_photo._pawn(self, "host", DEAD_BRIDGE)
                    guid = request.get("target")
                    if not native_gold.valid_guid(guid):
                        raise ValueError("Choose an exact camera from the host inventory")
                    try:
                        self.last_game = await bridge.command(action, pawn, guid, timeout=5)
                    except RuntimeError as error:
                        if str(error).startswith("mutation_unverified_"):
                            self.native_checkpoint_unsafe = self.stopping = True
                        raise
                    self.last_seen = time.monotonic()
                    proof = self.last_game.get("native_host_camera_equip_fixture", {})
                    if tuple(proof.get(field) for field in ("map", "pawn", "guid", "state")) != (
                        DEAD_BRIDGE, pawn, guid, "stock_camera_equipped"
                    ):
                        self.native_checkpoint_unsafe = self.stopping = True
                        raise RuntimeError("Headless camera equipment did not verify the exact stock item")
                    result = {"native_host_camera_equip_fixture": proof}
                elif action == native_turret_photo.HOST_INPUT_FIXTURE and self.host_camera_input and self.fixtures:
                    pawn = native_turret_photo._pawn(self, "host", native_turret_photo.DEAD_BRIDGE)
                    scope = self.last_game.get("native_host_camera_scope", {})
                    if scope.get("pawn") != pawn:
                        raise ValueError("Equip the exact stock camera on the enrolled test host")
                    self.last_game = await bridge.command(action, pawn, timeout=5)
                    self.last_seen = time.monotonic()
                    proof = self.last_game.get("native_host_camera_fixture", {})
                    if (proof.get("map"), proof.get("pawn"), proof.get("guid"), proof.get("stock_wrappers")) != (
                        native_turret_photo.DEAD_BRIDGE, pawn, scope.get("guid"), 2
                    ) or not 0 < proof.get("sequence", 0) < 2**53:
                        raise RuntimeError("The host stock shutter input did not verify")
                    result = {"native_host_camera_fixture": proof}
                elif action in native_host_dig.ACTIONS and self.fixtures:
                    result = await native_host_dig.perform(
                        self, bridge, action, request.get("target"), request.get("operation_id", path.stem))
                elif action == "native-host-dig-live-fixture" and self.native_host_dig_live_fixture:
                    from . import native_host_dig_live_fixture
                    result = await native_host_dig_live_fixture.perform(
                        self, bridge, request.get("target"), request.get("operation_id") or path.stem)
                elif action == native_host_dig_live.HANDOFF:
                    result = await native_host_dig_live.handoff(self, bridge, request.get("target"))
                elif action == native_package_handoff_journal.FIXTURE and self.fixtures:
                    result = await native_package_handoff_journal.fixture(self, bridge, request.get("target"))
                elif action in native_host_landmine.ACTIONS and self.fixtures:
                    result = await native_host_landmine.perform(self, bridge, action, request.get("target"),
                                                                 request.get("operation_id") or path.stem)
                elif action == native_turret_photo.BOARD_LIST:
                    result = await native_turret_photo.offers(self, bridge, "host", request.get("target"))
                elif action == native_board_contract.CATALOG:
                    target = request.get("target")
                    specialists = native_wire_board.catalog_specialists(self.last_game.get("map"), target)
                    result = await native_board_contract.catalog(
                        self, bridge, actor, target, specialized=specialists,
                        excluded=native_quest.AUTHORED_BOARD_ACTIONS - specialists)
                elif action == native_turret_photo.XP_FIXTURE and self.fixtures and request.get("target") is None:
                    result = await native_turret_photo.xp_fixture(self, bridge)
                elif action in native_computer_board.PREFLIGHTS and request.get("target") is None:
                    result = await native_computer_board.preflight(self, bridge, "host", spec=native_computer_board.PREFLIGHTS[action])
                elif action in native_computer_board.XP_FIXTURES and self.fixtures and request.get("target") is None:
                    result = await native_computer_board.xp_fixture(self, bridge, native_computer_board.XP_FIXTURES[action])
                elif action in native_computer_board.AUTHORED_APPROACHES and self.fixtures:
                    actor = request.get("target") or "host"
                    result = await native_computer_board.approach(self, bridge, actor, spec=native_computer_board.AUTHORED_APPROACHES[action])
                elif action == native_dialogue.APPROACH and self.dialogue_sessions and self.fixtures:
                    target = request.get("target") or "guest"
                    actor = self.roles().get(target, target)
                    result = await self.dialogue_sessions.approach(self, bridge, actor)
                elif action == native_dialogue.SEWER_FIXTURE and self.dialogue_sessions and self.fixtures:
                    target = request.get("target")
                    if target not in {"enter", "trade"} or self.last_game.get("map") != native_dialogue.CISTERN:
                        raise party.RuleError("Select the stock Sewer Thing trigger or trade response")
                    self.last_game = await bridge.command(action, target, timeout=4)
                    self.last_seen = time.monotonic()
                    result = {"menu": self.last_game.get("native_dialogue_sewer_host_menu")}
                elif action == "native-sewer-mushroom-fixture" and self.dialogue_sessions and self.fixtures:
                    target = request.get("target")
                    character = self.roles().get(target, target) if isinstance(target, str) else None
                    if not character or self.last_game.get("map") != native_dialogue.CISTERN:
                        raise party.RuleError("Select an authenticated guest at the Sewer Thing")
                    scope = self.dialogue_sessions.member_scope(self, character)
                    self.native_checkpoint_unsafe = True
                    try:
                        self.last_game = await bridge.command(action, scope[-1], timeout=5)
                        self.last_seen = time.monotonic()
                        proof = self.last_game.get("native_sewer_mushroom_fixture", {})
                        if (proof.get("map"), proof.get("pawn"), proof.get("quantity")) != (native_dialogue.CISTERN, scope[-1], 1):
                            raise RuntimeError("The Sewer Thing fixture did not verify the guest's mushroom")
                        await self.checkpoint_native(bridge, require_guest_frames=frozenset({character}))
                        self.native_checkpoint_unsafe = False
                        result = {"native_sewer_mushroom_fixture": proof}
                    except RuntimeError as error:
                        if str(error).startswith(("native_sewer_", "sewer_trade_refused_")):
                            self.native_checkpoint_unsafe = False
                            raise party.RuleError(str(error)) from error
                        raise
                    finally:
                        if self.native_checkpoint_unsafe:
                            self.stopping = True
                elif action in native_mosby_tape.APPROACHES and self.fixtures:
                    target = request.get("target") or "guest"
                    result = await native_mosby_tape.approach(self, bridge, self.roles().get(target, target), request.get("amount"),
                                                           profile=native_mosby_tape.APPROACHES[action])
                elif action == native_mindcore_carry.APPROACH_FIXTURE and self.fixtures:
                    result = await native_mindcore_carry.approach_fixture(self, bridge, request.get("target"))
                elif action == native_datasilo_lift.FIXTURE and self.fixtures:
                    result = await native_datasilo_lift.exercise_fixture(self, bridge, request.get("target"))
                elif action == native_datasilo_lift.STAGE_RIDER and self.fixtures:
                    result = await native_datasilo_lift.stage_rider(self, bridge, request.get("target"))
                elif action == native_datasilo_door.FIXTURE and self.fixtures:
                    result = await native_datasilo_door.exercise_fixture(self, bridge, request.get("target"))
                elif action == native_datasilo_door.STAGE_PAWN and self.fixtures:
                    result = await native_datasilo_door.stage_pawn(self, bridge, request.get("target"))
                elif action == native_authored_pickup.CISTERN_LOCKER_FIXTURE and self.fixtures:
                    if self.last_game.get("map") != CISTERN or request.get("target") is not None:
                        raise ValueError("The isolated Cistern locker fixture requires the exact host world")
                    self.last_game = await bridge.command(action, timeout=7)
                    self.last_seen = time.monotonic()
                    result = {"locker": self.last_game["ack"]["message"]}
                elif action == native_cistern_lockpick.FIXTURE and self.fixtures:
                    result = await native_cistern_lockpick.perform(self, bridge, request.get("target"))
                elif action in (native_mindcore_fixture.INSTALL, native_mindcore_fixture.APPROACH,
                                native_mindcore_fixture.CARRY, native_mindcore_fixture.DECK_LOAD) and self.fixtures:
                    result = await native_mindcore_fixture.perform(self, bridge, action, request.get("target"), request.get("amount"))
                elif action in (native_mosby_tape.READINGS_PREFLIGHT, native_mosby_tape.DRILL.verb("preflight")):
                    result = await native_mosby_tape.preflight(self, bridge, "host", action, request.get("target"))
                elif action == native_mosby_tape.DRILL.verb("convert"):
                    result = await native_mosby_tape.convert(self, bridge, "host", request.get("target"),
                                                             request.get("operation_id") or path.stem, profile=native_mosby_tape.DRILL)
                elif action == native_prototype_drill.PREFLIGHT:
                    result = await native_prototype_drill.preflight(self, bridge, "host", action, request.get("target"))
                elif action == native_meet_broker.PREFLIGHT and request.get("target") is None:
                    result = await native_meet_broker.preflight(self, bridge, "host")
                elif action == native_meet_broker.APPROACH and self.fixtures:
                    result = await native_meet_broker.approach(self, bridge, request.get("target") or "host")
                elif action == native_computer_board.APPROACH and self.fixtures:
                    actor = self.roles().get(request.get("target") or "host")
                    result = await native_computer_board.approach(self, bridge, actor)
                elif action in native_flood_jammer.PREFLIGHTS and request.get("target") is None:
                    result = await native_flood_jammer.preflight(self, bridge, "host", native_flood_jammer.COMMANDS[action])
                elif action in native_flood_jammer.XP_FIXTURES and request.get("target") is None:
                    result = await native_flood_jammer.xp_fixture(self, bridge, native_flood_jammer.XP_FIXTURES[action])
                elif action in native_flood_jammer.APPROACHES and self.fixtures:
                    actor = self.roles().get(request.get("target") or "host")
                    result = await native_flood_jammer.approach(self, bridge, actor, native_flood_jammer.COMMANDS[action])
                elif action == native_lenny.AIM:
                    actor = self.roles().get(request.get("target") or "guest")
                    result = await native_lenny.aim_fixture(self, bridge, actor, request.get("item_guid"))
                elif action == native_spratt_fixture.AIM:
                    actor = self.roles().get(request.get("target") or "guest")
                    result = await native_spratt_fixture.aim(self, bridge, actor, request.get("item_guid"))
                elif action == native_spratt_fixture.REVIVE:
                    actor = self.roles().get(request.get("target") or "guest")
                    result = await native_spratt_fixture.revive(self, bridge, actor)
                elif action == native_lenny.REVIVE_APPROACH:
                    actor = self.roles().get(request.get("target") or "guest")
                    result = await native_lenny.revive_approach(self, bridge, actor)
                elif action in native_flood_jammer.AIMS:
                    actor = self.roles().get(request.get("target") or "guest")
                    result = await native_flood_jammer.aim_fixture(self, bridge, actor, request.get("item_guid"), native_flood_jammer.COMMANDS[action])
                elif action == native_wire_quest.APPROACH:
                    actor = self.roles().get(request.get("target") or "host")
                    result = await native_wire_quest.approach(self, bridge, actor)
                elif action == native_wire_board.FIXTURE and self.wire_board_enabled and self.fixtures:
                    selection = native_wire_board.fixture_selection(self.last_game.get("map"), request.get("target"))
                    self.last_game = await bridge.command(native_wire_board.FIXTURE, *selection, timeout=4)
                    result = {"native_wire_board": self.last_game.get("native_wire_board", {})}
                elif action == native_wire_board.STOCK_F_FIXTURE and self.wire_board_enabled and self.fixtures:
                    selection = native_wire_board.stock_fixture_board(self.last_game.get("map"), request.get("target"))
                    self.last_game = await bridge.command(native_wire_board.STOCK_F_FIXTURE, *selection, timeout=4)
                    result = {"native_wire_board_stock": self.last_game.get("native_wire_board_stock", {})}
                elif action == native_wire_board.STOCK_FIXTURE and self.wire_board_enabled and self.fixtures:
                    selection = native_wire_board.stock_fixture_selection(
                        self.last_game.get("map"), request.get("target"),
                        self.last_game.get("native_wire_board_stock", {}).get("state") == "visible")
                    self.last_game = await bridge.command(action, *selection, timeout=4)
                    result = {"native_wire_board_stock": self.last_game.get("native_wire_board_stock", {})}
                elif action in ("native-broker-issue-fixture", "native-broker-drill-issue-fixture") and self.fixtures:
                    quest_id = native_broker.DRILL_ID if action == "native-broker-drill-issue-fixture" else native_broker.QUEST_ID
                    result = await native_broker.action(self, bridge, request.get("target") or "host",
                                                        "native-quest-start", fixture=True, quest_id=quest_id)
                elif action == "native-broker-position-fixture" and self.fixtures:
                    slot, point = request.get("target"), request.get("entrance")
                    if slot not in ("host", "guest") or point not in ("issue", "redeem"):
                        raise ValueError("Choose a Broker fixture pawn and issue or redeem position")
                    pawn = self.last_game.get("pawns", {}).get("local" if slot == "host" else "guest", {}).get("name")
                    if not pawn or slot == "guest" and pawn != self.guest_pawn:
                        raise ValueError("The fixture requires an already enrolled pawn")
                    snapshot = await bridge.command(action, pawn, point, timeout=6)
                    proof = snapshot.get("native_broker_position", {})
                    if (proof.get("pawn") != pawn or proof.get("point") != point
                            or proof.get("map") != self.last_game.get("map") or None in proof.get("location", [None])):
                        raise RuntimeError("The stock Broker fixture position was not verified")
                    self.last_game, self.last_seen = snapshot, time.monotonic()
                    result = {"native_broker_position": proof}
                elif action == "native-broker-grant-manifest" and self.fixtures:
                    guid = request.get("target")
                    if not native_gold.valid_guid(guid):
                        raise ValueError("The Broker fixture requires a valid exact Manifest GUID")
                    snapshot = await bridge.command(action, guid, timeout=6)
                    proof = snapshot.get("native_broker", {})
                    if proof.get("manifest_guid") != guid or proof.get("id") != native_broker.QUEST_ID:
                        raise RuntimeError("The native Broker fixture Manifest was not verified")
                    self.last_game, self.last_seen = snapshot, time.monotonic()
                    result = {"native_broker": proof, "revision": await self.checkpoint_native(bridge)}
                elif action == "native-broker-drill-seed-fixture" and self.fixtures:
                    guid = request.get("target")
                    pawn = self.last_game.get("pawns", {}).get("local", {}).get("name")
                    if not pawn or not native_gold.valid_guid(guid):
                        raise ValueError("The stock Drill Head fixture requires an exact host and GUID")
                    snapshot = await bridge.command(action, pawn, guid, timeout=6)
                    proof = snapshot.get("native_broker", {})
                    if proof.get("manifest_guid") != guid or proof.get("id") != native_broker.DRILL_ID:
                        raise RuntimeError("The exact native Drill Head fixture did not verify")
                    self.last_game, self.last_seen = snapshot, time.monotonic()
                    result = {"native_broker": proof, "revision": await self.checkpoint_native(bridge)}
                elif action == "native-broker-drill-inspect" and self.last_game.get("map") == native_broker.BLACK_MARKET:
                    pawn = self.last_game.get("pawns", {}).get("local", {}).get("name")
                    if not pawn:
                        raise ValueError("The exact current Broker host pawn is unavailable")
                    proof = await native_broker._command(self, bridge, action, pawn, quest_id=native_broker.DRILL_ID)
                    result = {"native_broker": proof}
                elif (action == "native-inventory-probe" and self.native_backend == "cpp"
                      and self.fixtures and not self.native_guest):
                    snapshot = await bridge.command(action, timeout=4)
                    result = {"native_inventory_canary": snapshot.get("native_inventory_canary")}
                elif action == native_smg_hold.FIXTURE and self.fixtures:
                    result = await native_smg_hold.exercise(self, bridge, request.get("target"), request.get("item_guid"),
                                                           request.get("milliseconds"), request.get("amount"))
                elif action == "native-host-downed-inventory-fixture" and self.fixtures and self.native_guest:
                    pawn = self.last_game.get("pawns", {}).get("local", {}).get("name")
                    if (not pawn or request.get("target") is not None or self.last_game.get("map") != MAP
                            or self.last_game.get("state") != "hosting" or time.monotonic() - self.last_seen > POSITION_MAX_AGE):
                        raise ValueError("The stock inventory fixture requires the current local Playtest host")
                    snapshot = await bridge.command(action, pawn, timeout=5)
                    report = snapshot.get("player_local_input", {})
                    if (report.get("pawn"), report.get("state"), report.get("host_inventory")) != (pawn, "standing", "open"):
                        raise RuntimeError("The stock InventoryScreen did not verify that it opened for the local host")
                    self.last_game, self.last_seen = snapshot, time.monotonic()
                    result = {"player_local_input": report}
                elif (action in ("native-death-probe", "native-damage-probe", "native-guest-damage", "native-host-damage")
                      and self.native_backend and self.fixtures):
                    if (action in ("native-guest-damage", "native-host-damage")) != self.native_guest:
                        raise ValueError("Use the damage probe for this host's native ownership mode")
                    target = request.get("target")
                    supported_roles = self.roles() if action == "native-guest-damage" else ("host", "guest")
                    if target not in supported_roles:
                        raise ValueError("Choose a current host or guest role for the native death probe")
                    alias, _ = self.role_pawn(target)
                    if not alias:
                        raise ValueError("The exact native death probe pawn is unavailable")
                    snapshot = await bridge.command(action, alias, timeout=4)
                    result = {"native_death_hook": snapshot.get("native_death_hook"),
                              "native_damage_canary": snapshot.get("native_damage_canary")}
                elif action == "quest-probe" and self.fixtures:
                    snapshot = await bridge.command(action, timeout=4)
                    result = {"native_quest": snapshot.get("native_quest")}
                elif action == "native-friendly-fire" and self.native_guest and self.fixtures:
                    snapshot = await bridge.command(action, timeout=4)
                    result = {"native_friendly_fire": snapshot.get("native_friendly_fire")}
                elif action in ("native-hazard-position", "native-hazard-start", "native-hazard-return"):
                    result = await self.native_hazard(bridge, action)
                elif action in {"native-anomaly-field-fixture", "native-anomaly-trigger-fixture", "native-electrode-retire-fixture",
                                "native-canister-prepare-fixture", "native-canister-shoot-fixture",
                                "native-canister-ignite-fixture", "native-fixed-explosive-prepare-fixture",
                                "native-fixed-explosive-shoot-fixture"} and self.fixtures:
                    snapshot = await bridge.command(action, request.get("target") or "-", timeout=4)
                    result = {"native_anomaly_field": snapshot.get("native_anomaly_field", {})}
                elif action == "native-fall-position" and self.native_guest and self.fixtures:
                    guest = self.last_game.get("pawns", {}).get("guest", {})
                    scope = self.last_game.get("native_fall", {})
                    if (self.last_game.get("map") != MAP or not self.guest_pawn or guest.get("name") != self.guest_pawn
                            or scope.get("state") != "ready" or scope.get("pawn") != self.guest_pawn
                            or not guest.get("health") or guest["health"] <= 0 or self.fall_origin):
                        raise ValueError("The staged enrolled guest fall fixture is unavailable")
                    x, y, z = guest["location"]
                    await bridge.restore("guest", {"location": [x, y, z + 6500]})
                    self.fall_origin = (self.guest_pawn, [x, y, z])
                    result = {"pawn": self.guest_pawn, "height_uu": 6500, "before": scope}
                elif action == "native-fall-return" and self.native_guest and self.fixtures:
                    character = self.roles().get("guest")
                    if (self.last_game.get("map") != MAP or not self.fall_origin or self.fall_origin[0] != self.guest_pawn
                            or not character or not self.party["players"][character]["downed"]):
                        raise ValueError("The fall fixture can only return its exact downed guest")
                    self.last_game = await bridge.restore("guest", {"location": self.fall_origin[1]})
                    self.last_seen = time.monotonic()
                    self.fall_origin = None
                    result = {"native_fall_guest_returned": True}
                elif action in ("vitals-probe", "vitals-reset") and self.fixtures:
                    snapshot = await bridge.command(action, timeout=4)
                    result = {"native_vitals_probe": snapshot.get("native_vitals_probe")}
                elif action == "travel":
                    result = await self.travel(bridge, transport, request.get("target"))
                    success = result.pop("ok")
                    self.control.respond(path, success, **result)
                    continue
                elif action in ("native-exit-position", "native-exit-wall-probe") and self.native_zones and self.fixtures:
                    target = request.get("target")
                    entrance = request.get("entrance")
                    exit_actor = request.get("exit_actor")
                    placing = action == "native-exit-position"
                    if target not in self.roles():
                        raise ValueError("Specify a current player for the exit fixture")
                    if exit_actor is not None and (not isinstance(exit_actor, str) or not entrance or not self.expanded_zones):
                        raise ValueError("A named exit fixture requires an exact expanded stock entrance and actor")
                    if entrance is not None:
                        source = self.last_game.get("map")
                        legacy_tag = any(area == source and tag == entrance for (area, _), tag in AUTHORED_EXITS.items())
                        expanded_matches = sum(route.source == source and route.entrance == entrance
                                               and (exit_actor is None or route.actor == exit_actor)
                                               and (not placing or route.kind == "overlap")
                                               for route in AUTHORED_ROUTES) if self.expanded_zones else 0
                        if expanded_matches > 1:
                            raise ValueError("The staged entrance has multiple stock exits. Choose an exact --exit-actor")
                        if not (expanded_matches == 1 or exit_actor is None and legacy_tag):
                            raise ValueError("Choose an authored exit entrance tag in the host's current map")
                    alias, binding = self.role_pawn(target)
                    if not alias:
                        raise ValueError("The exit fixture pawn is unavailable")
                    arguments = [action, binding.pawn if binding else alias]
                    position = request.get("exit_position")
                    alternate = request.get("amount")
                    if alternate is not None and (type(alternate) is not int or not 1 <= alternate <= 8
                                                  or not placing or position != "near" or exit_actor is None
                                                  or self.last_game.get("map") == GOLD_NEXUS):
                        raise ValueError("A lane from 1 through 8 requires a near position at an exact stock mainland overlap")
                    if placing:
                        if position not in ("near", "inside", "far"):
                            raise ValueError("Choose a position for the exit fixture")
                        arguments.append(position)
                    if entrance:
                        arguments.append(entrance)
                    if exit_actor is not None:
                        arguments.append(exit_actor)
                    if alternate is not None:
                        arguments.append(str(alternate))
                    snapshot = await bridge.command(*arguments, timeout=4)
                    if placing:
                        result = {"native_zone": snapshot.get("native_zone"), "target": target,
                                  "position": position, "entrance": entrance}
                    else:
                        report = snapshot.get("native_zone_wall")
                        result = {"native_zone_wall": dict(report, probe=snapshot.get("ack", {}).get("message", ""))
                                  if report else report}
                    if exit_actor is not None:
                        result["exit_actor"] = exit_actor
                elif action in ("native-door-position", "native-door-probe") and self.native_zones and self.fixtures:
                    target = request.get("target")
                    if target not in self.roles():
                        raise ValueError("Specify a current player for the door fixture")
                    alias, binding = self.role_pawn(target)
                    if not alias:
                        raise ValueError("The door fixture pawn is unavailable")
                    arguments = [action, binding.pawn if binding else alias]
                    if action == "native-door-position":
                        position = request.get("exit_position")
                        if position not in ("near", "far"):
                            raise ValueError("Specify a near or far door fixture position")
                        arguments.append(position)
                    if entrance := request.get("entrance"):
                        if not self.expanded_zones or not any(
                            route.kind == "door" and route.source == self.last_game.get("map")
                            and route.entrance == entrance for route in AUTHORED_ROUTES
                        ):
                            raise ValueError("Choose an authored door entrance in the current map")
                        arguments.append(entrance)
                    snapshot = await bridge.command(*arguments, timeout=4)
                    result = {"native_zone": snapshot.get("native_zone"), "native_door": snapshot.get("native_door")}
                elif action == "native-cistern-keypad" and self.expanded_zones and self.fixtures:
                    key = request.get("amount")
                    if type(key) is not int or not 0 <= key <= 11 or self.last_game.get("map") != CISTERN:
                        raise ValueError("Supply one stock keypad index from 0 through 11 in the Cistern")
                    snapshot = await bridge.command(action, str(key), timeout=4)
                    proof = snapshot.get("native_cistern_keypad", {})
                    if (proof.get("map") != CISTERN or proof.get("key") != key
                            or proof.get("pawn") != snapshot.get("pawns", {}).get("local", {}).get("name")
                            or not proof.get("door", "").endswith("Dungeon_TransitionDoor_BP_C_2")):
                        raise RuntimeError("The stock Cistern keypad action was not verified")
                    result = {"native_cistern_keypad": proof}
                elif action == "native-transport-probe" and self.native_zones and self.fixtures:
                    result = await probe_transport(bridge, request.get("target"))
                elif action in ("native-matrix-inspect", "native-matrix-seed", "native-matrix-equip",
                                "native-matrix-fuel", "native-matrix-probe"):
                    result = await matrix_service.control_action(self, bridge, action.removeprefix("native-matrix-"), request)
                elif (action in ("native-gold-seed", "native-gold-inspect", "native-gold-use-probe",
                                 "native-gold-action-probe", "native-blue-seed", "native-blue-inspect",
                                 "native-blue-use-probe", "native-red-seed", "native-red-inspect",
                                 "native-red-use-probe", "native-green-seed", "native-green-inspect",
                                 "native-green-use-probe", "native-purple-seed", "native-purple-inspect",
                                 "native-purple-use-probe")
                      and self.native_zones and self.fixtures and GOLD_NEXUS in self.allowed_maps):
                    _, cube, operation = action.split("-", 2)
                    _, item = await self.checked_cube(bridge, cube, operation, request.get("target"))
                    result = {f"native_{cube}": item}
                elif action == "native-blue-rest-fixture" and self.native_zones and self.fixtures:
                    _, route = await self.blue_route(bridge, action)
                    result = {"native_blue_route": route}
                elif (action in {f"native-{kind}-{operation}" for kind in native_dream.BASE_SECONDS
                                 for operation in ("seed", "inspect", "use-probe")}
                      and self.native_zones and self.fixtures):
                    kind = "fruiting-stardust" if action.startswith("native-fruiting-") else "stardust"
                    operation = action.removeprefix(f"native-{kind}-")
                    arguments = ()
                    if operation == "seed":
                        amount = request.get("amount")
                        if type(amount) is not int or not 1 <= amount <= native_dream.MAX_STACK:
                            raise ValueError("Supply a positive Stardust stack quantity in --amount")
                        arguments = (str(amount),)
                    _, item = await self.stardust_operation(bridge, operation, request.get("target"), *arguments, kind=kind)
                    result = {"native_" + kind.replace("-", "_"): item}
                elif action == "native-dream-tarot-fixture" and self.native_zones and self.fixtures:
                    flag, points = request.get("target"), request.get("amount")
                    if flag not in native_dream.TAROT_DESTINATIONS or not flag or type(points) is not int or not 1 <= points <= 100:
                        raise ValueError("The Tarot fixture requires a qualified flag and positive points")
                    native_zone_lease.renew(bridge)
                    await bridge.command(action, flag, str(points), timeout=4)
                    result = {"flag": flag, "points": points}
                elif action == "native-dream-power-fixture" and self.native_zones and self.fixtures:
                    if not self.dream_isolated(self.last_game) or not native_dream.visit(self.party):
                        raise ValueError("The stock power fixture requires an active isolated dream visit")
                    native_zone_lease.renew(bridge)
                    snapshot = await bridge.command(action, timeout=4)
                    result = {"native_dream_isolation": snapshot.get("native_dream_isolation")}
                elif action in ("native-dream-stone-position", "native-dream-stone-fixture") and self.native_zones and self.fixtures:
                    slot = request.get("target") or "host"
                    if slot not in self.roles() or not self.dream_isolated(self.last_game, destination=BLACK_OCEAN):
                        raise ValueError("Choose an enrolled participant during the Black Ocean visit")
                    alias, binding = self.role_pawn(slot)
                    pawn = binding.pawn if binding else self.last_game.get("pawns", {}).get(alias, {}).get("name")
                    if not pawn:
                        raise ValueError("The exact Black Ocean fixture pawn is unavailable")
                    native_zone_lease.renew(bridge)
                    snapshot = await bridge.command(action, pawn, timeout=5)
                    self.last_game, self.last_seen = snapshot, time.monotonic()
                    result = {"native_black_stone": snapshot.get("native_black_stone", {})}
                elif action == "native-rest-inspect":
                    result = {"native_rest": await native_rest.checked(self, bridge, action)}
                elif action == "native-rest":
                    result = await native_rest.perform(self, bridge, request.get("operation_id") or path.stem,
                                                       request.get("amount"))
                elif action == "native-rest-approach" and self.fixtures:
                    probe = await native_rest.checked(self, bridge, "native-rest-inspect")
                    rest = {"source": probe["map"], "destination": probe["map"], "bed": probe["bed"]}
                    self.last_game = await self.blue_arrival(bridge, rest)
                    self.last_seen = time.monotonic()
                    result = {"native_rest": await native_rest.checked(self, bridge, "native-rest-inspect")}
                elif action == "native-rest-ui-fixture" and self.fixtures:
                    hours = request.get("amount")
                    proof = await native_rest.checked(self, bridge, "native-rest-inspect")
                    if type(hours) is not int or not 0 <= hours <= 10 or not proof["eligible"]:
                        raise ValueError("The exact stock bed and sleep hours are required")
                    snapshot = await bridge.command(action, proof["pawn"], str(hours), timeout=6)
                    result = {"native_rest_hook": snapshot.get("native_rest_hook", {})}
                elif action == "native-rest-insomnia-fixture" and self.fixtures:
                    proof = await native_rest.checked(self, bridge, "native-rest-inspect")
                    snapshot = await bridge.command(action, proof["pawn"], timeout=6)
                    result = {"native_rest_hook": snapshot.get("native_rest_hook", {})}
                elif action == "native-rest-dead-bridge-rep-fixture" and self.fixtures:
                    mode = request.get("target")
                    if (mode not in ("eligible", "hostile") or self.last_game.get("map") != DEAD_BRIDGE
                            or self.stopping or self.transitioning or self.native_checkpoint_unsafe
                            or self.party["players"]["host"]["downed"] or self.party["wipe"]):
                        raise ValueError("Choose a stock Dead Bridge reputation fixture state on an active standing host")
                    try:
                        proof = await native_rest.checked(self, bridge, action, mode)
                    except RuntimeError as error:
                        if str(error).startswith("mutation_unverified_native_rest_dead_bridge_fixture"):
                            self.native_checkpoint_unsafe = self.stopping = True
                        raise
                    result = {"native_rest": proof, "stock_hostile_callback_verified": mode == "hostile"}
                elif action == "native-rest-guest-interaction-fixture" and self.fixtures:
                    character = self.roles().get(request.get("target") or "guest")
                    owner = self.native_recipients().get(character)
                    if not owner:
                        raise ValueError("Choose an enrolled stock rest guest")
                    snapshot = await bridge.command(action, owner["pawn"], timeout=6)
                    result = {"native_rest_guard": snapshot.get("native_rest_guard", {})}
                elif action == "walk":
                    await bridge.walk(request.get("x"), request.get("y"), request.get("milliseconds"),
                                      continuous=request.get("continuous", False))
                    result = {"movement_scheduled": True}
                elif action in ("interact", "buy", "test-damage", "test-quest-reward", "rest", "keep"):
                    result = self.act("host", request.get("operation_id") or path.stem,
                                      action, request.get("target"), request.get("amount"),
                                      retained=request.get("retained"))
                elif action == "leave-session":
                    if not isinstance(bridge.process, EmbeddedEngine) or not self.native_zones:
                        raise ValueError("Open an integrated co-op campaign to end it from the game")
                    result = await self.end_session(bridge, transport)
                elif action == "checkpoint" or action == "stop":
                    if self.smg_holds:
                        await self.smg_holds.settle(bridge, stop_all=True)
                    result = {"revision": await self.checkpoint_native(bridge)}
                    self.control.event("checkpoint_saved", revision=result["revision"], command_id=path.stem)
                    if action == "stop":
                        if not resident_native:
                            await native_enemy_loot.observe(self, bridge)
                        self.stopping = True
                else:
                    raise ValueError("Action unavailable on the host")
                self.control.respond(path, True, **result)
            except (ValueError, OSError, CampaignError, RuntimeError) as error:
                if self.native_checkpoint_unsafe:
                    self.stopping = True
                self.control.respond(path, False, error=str(error))

    async def native_hazard(self, bridge: Bridge, action: str) -> dict:
        if not self.native_guest or not self.fixtures or self.last_game.get("map") != MAP or not self.guest_pawn:
            raise ValueError("The stock hazard probe requires the paired C++ fixtures")
        status = self.last_game.get("native_hazard", {})
        if action == "native-hazard-position":
            if self.hazard_origin:
                raise ValueError("Return the guest from the previous hazard probe first")
            position = _pawn(self.last_game, "guest")
            if not position or any(axis is None for axis in position["location"]):
                raise ValueError("The guest's safe return position is unavailable")
            await bridge.command(action, self.guest_pawn, timeout=4)
            self.hazard_origin = (self.guest_pawn, position)
            return {"hazard_positioned": True}
        if not self.hazard_origin or self.hazard_origin[0] != self.guest_pawn:
            raise ValueError("The exact hazard probe pawn is unavailable")
        if action == "native-hazard-start":
            snapshot = await bridge.command(action, self.guest_pawn, timeout=4)
            return {"native_hazard": snapshot.get("native_hazard")}
        if status.get("state") not in ("downed", "stopped", "failed", "timeout"):
            raise ValueError("The stock gas must finish shutting down before moving the guest")
        await bridge.restore("guest", dict(self.hazard_origin[1], health=None))
        self.hazard_origin = None
        return {"hazard_guest_returned": True}

    def deliver_native_deaths(self, bridge: Bridge) -> None:
        self.pending_native_deaths.extend(bridge.native_deaths())
        if time.monotonic() - self.last_seen > POSITION_MAX_AGE:
            return
        pending = []
        for slot, operation_id, pawn in self.pending_native_deaths:
            observed = self.last_game.get("pawns", {}).get(slot, {}).get("name")
            target = self.roles().get("host" if slot == "local" else "guest")
            last_target = None
            if slot == "guest" and observed is None and self.native_guest_position and target and pawn:
                actor, prior, position, observed_at = self.native_guest_position
                if (actor == target and prior == pawn == self.guest_pawn
                        and position["map"] == self.last_game.get("map")
                        and time.monotonic() - observed_at <= POSITION_MAX_AGE):
                    last_target = position
            if (pawn and pawn != observed and not last_target) or (self.native_guest and not pawn):
                self.control.event("native_death_rejected", operation_id=operation_id, reason="pawn_identity_changed")
                continue
            try:
                if last_target:
                    self.act("host", operation_id, "native-down", target, 1000, last_native_target=last_target)
                else:
                    self.act("host", operation_id, "native-down", target, 1000)
            except OSError:
                pending.append((slot, operation_id, pawn))
            except (ValueError, RuntimeError) as error:
                self.control.event("native_death_rejected", operation_id=operation_id, reason=str(error))
        self.pending_native_deaths = pending

    async def release_native_exit(self, bridge: Bridge, source: str, *, crossing: int | None = None) -> None:
        if self.stopping or self.last_game.get("state") != "hosting" or self.last_game.get("map") != source:
            return
        if self.resident_native_host:
            if crossing is None or self.native_profile is None:
                return
            command = "native-resident-host-travel-release"
            arguments = self.native_profile.id, str(crossing)
        else:
            command = "native-exit-release"
            arguments = (source,) if self.last_game.get("native_zone_party_guard") else ()
        with contextlib.suppress(OSError, RuntimeError):
            await bridge.command(command, *arguments, timeout=3)

    async def service_authored_zone_requests(self, bridge: Bridge, transport) -> None:
        if not (self.expanded_zones or self.resident_native_host):
            return
        for sequence, route, crossing in bridge.authored_zone_requests():
            try:
                result = await self.travel_authored(bridge, transport, route, exit_crossing=crossing)
            except (OSError, RuntimeError, ValueError) as error:
                if not self.resident_native_host or self.stopping:
                    raise
                result = {"ok": False, "error": str(error)}
            self.control.event("native_authored_zone_request", sequence=sequence, source=route.source,
                               destination=route.destination, actor=route.actor, entrance=route.entrance,
                               kind=route.kind, travel_time_step=route.travel_time_step, discovered=route.discovered,
                               exit_crossing=crossing, result=result)
            if not result["ok"]:
                await self.release_native_exit(bridge, route.source, crossing=crossing)

    def refresh_native_zone_heartbeat(self, bridge: Bridge, now: float) -> None:
        if now < self.next_zone_heartbeat or now - self.last_seen >= 1:
            return
        roster = signature = None
        if self.native_zone_walls:
            recipients = self.native_recipients()
            labels = self.store.character_names(recipients)
            area = self.last_game.get("map", "")
            members = tuple((owner["pawn"], owner["role"], labels[character])
                            for character, owner in recipients.items() if character in labels)
            inbox = native_zone_lease.memory_bridge(bridge)
            signature = inbox, area, members
            if inbox is None or signature != self._zone_roster:
                roster = "\n".join((area, *("\t".join(member) for member in members))) + "\n"
        native_zone_lease.renew(bridge, roster)
        self._zone_roster = signature
        self.next_zone_heartbeat = now + 0.6

    async def service_native_rest_requests(self, bridge: Bridge, transport) -> None:
        rests = (bridge.resident_rest_requests() if self.resident_native_host else
                 ((*entry, None) for entry in bridge.native_rest_requests()))
        for operation_id, source, pawn, bed, hours, insomnia, sequence in rests:
            local = self.last_game.get("pawns", {}).get("local", {}).get("name")
            site = native_blue.bed_actor(source, bed) if self.resident_native_host else native_rest.site(source)
            if source != self.last_game.get("map") or not site or pawn != local or bed != site[2]:
                continue
            try:
                await native_rest.perform(self, bridge, operation_id, hours, insomnia=insomnia,
                                          sequence=sequence, transport=transport, actor=bed)
            except (OSError, RuntimeError, ValueError) as error:
                self.control.event("native_rest_input_denied", operation_id=operation_id, reason=str(error))
                if self.stopping:
                    return

    async def service_native_zones(self, bridge: Bridge, transport, now: float) -> None:
        self.refresh_native_zone_heartbeat(bridge, now)
        await self.service_native_rest_requests(bridge, transport)
        if self.stopping:
            return
        await self.service_authored_zone_requests(bridge, transport)
        if self.matrix_supported:
            for request in bridge.native_matrix_requests():
                try:
                    result = await matrix_service.activate(self, bridge, transport, request)
                except (OSError, RuntimeError, ValueError) as error:
                    if self.stopping:
                        raise
                    result = {"ok": False, "error": str(error)}
                self.control.event("native_matrix_request", sequence=request.sequence, source=request.source,
                                   guid=request.guid, action=request.action, result=result)
        for cube, activate in (("gold", self.activate_gold), ("blue", self.activate_blue),
                               ("red", self.activate_red), ("green", self.activate_green),
                               ("purple", partial(self.activate_random_cube, cube="purple")),
                               ("stardust", self.activate_stardust),
                               ("fruiting-stardust", partial(self.activate_stardust, kind="fruiting-stardust"))):
            for request in bridge.native_cube_requests(cube):
                try:
                    result = await activate(bridge, transport, request)
                except (OSError, RuntimeError, ValueError) as error:
                    self.control.event(f"native_{cube}_request_failed", sequence=request.sequence,
                                       source=request.source, guid=request.guid, error=str(error))
                    if self.stopping:
                        raise
                    result = {"ok": False, "error": str(error)}
                self.control.event(f"native_{cube}_request", sequence=request.sequence, source=request.source,
                                   guid=request.guid, entry=request.entry, position=request.location, result=result)
        for sequence, source, destination, entrance in bridge.native_zone_requests():
            if self.last_game.get("state") != "hosting" or self.last_game.get("map") != source:
                continue
            try:
                result = await self.travel(bridge, transport, destination, entrance=entrance)
            except (RuntimeError, OSError, TimeoutError) as error:
                result = {"ok": False, "error": str(error)}
            self.control.event("native_zone_request", sequence=sequence, source=source, destination=destination,
                               result=result)
            if not result["ok"]:
                await self.release_native_exit(bridge, source)

    def should_keep_native_scope(self) -> bool:
        return bool(not self.native_guest or (
            self.roles().get("guest") and self.guest_pawn
            and self.last_game.get("native_guest_save", {}).get("pawn") == self.guest_pawn
        ))

    def game_link_connected(self, transport) -> bool:
        return bool(self.guest and transport.connected(self.guest["guest_id"]))

    async def renew_native_scope(self, bridge: Bridge) -> None:
        sequence, seen = None, 0.0
        dig_armed = False
        try:
            while not self.stopping and bridge.process.poll() is None:
                game = bridge.snapshot()
                now = time.monotonic()
                if game and game.get("sequence") != sequence:
                    sequence, seen = game.get("sequence"), now
                hosting = game and game.get("state") == "hosting" and now - seen < 1.5
                timestamp = int(time.time()) if hosting else 0
                if hosting:
                    if self.should_keep_native_scope():
                        if bridge.local_bridge is not None:
                            bridge.local_bridge.publish_native_events_heartbeat(timestamp)
                        elif not isinstance(bridge.process, EmbeddedEngine):
                            with contextlib.suppress(OSError):
                                write_text(bridge.directory / "native-events-heartbeat", f"{timestamp}\n")
                    if self.wire_board_enabled and game.get("map") in self.allowed_maps - PLAYTEST_MAPS:
                        with contextlib.suppress(OSError):
                            native_wire_board.renew(bridge, game["map"], timestamp)
                # The host can use the stock shovel before any guest binds their separate save.
                dig_eligible = hosting and self.native_host_dig_live and game.get("map") == CROSSROADS
                if dig_eligible or dig_armed:
                    with contextlib.suppress(OSError):
                        applied = _set_host_dig_heartbeat(bridge, timestamp if dig_eligible else 0)
                        dig_armed = bool(dig_eligible and applied)
                await asyncio.sleep(.4)
        finally:
            if dig_armed:
                with contextlib.suppress(OSError):
                    _set_host_dig_heartbeat(bridge, 0)

    async def run(self, bridge: Bridge, transport, *, pause_exit=None) -> None:
        self.relay = transport
        if self.resident_native_host:
            self.prop_carry_bridge = bridge
            if self.mindcore_carry:
                self.mindcore_carry.bridge = bridge
            pose_link = isinstance(transport, link.HostLink)
            if pose_link:
                transport.set_prop_pose_handler(self.receive_prop_pose)
                transport.set_drop_pose_handler(self.receive_drop_pose)
            footstep_io = (native_footsteps.HostFootsteps(self, bridge, transport, resident=True)
                           if pose_link and native_footsteps.enabled(bridge) else None)
            if footstep_io is not None:
                transport.set_footstep_handler(footstep_io.receive)
            presentation_ready = asyncio.Event() if pose_link else None
            workers = []
            if pose_link:
                # A failed cue or early-update stream must not change the host's
                # checkpoint outcome. The main loop still settles gameplay.
                workers.append(start_background_worker(self.control, "host", "world-updates",
                                                       self.relay_gameplay_changes(transport)))
                workers.append(start_background_worker(self.control, "host", "weapon-cue-capture",
                    native_weapon_fire_view.relay_resident_host(self, bridge, transport, footsteps=footstep_io,
                                                               ready=presentation_ready)))
                if resident_avatar_motion.enabled(bridge):
                    workers.append(start_background_worker(self.control, "host", "avatar-pose",
                                                           resident_avatar_motion.relay(self, bridge, transport)))
            try:
                mailbox = bridge.local_bridge
                request_subscribers = (self.native_request_ready,) if self.native_loot_input else ()
                wake = (mailbox.resident_crate_input_wake(*request_subscribers, presentation_ready=presentation_ready)
                        if mailbox is not None and (self.native_loot_input or presentation_ready is not None)
                        else contextlib.nullcontext())
                async with wake as ready:
                    await self.run_resident_host(bridge, transport, pause_exit=pause_exit,
                                                 native_input_wake=ready is not None and self.native_loot_input)
            finally:
                self.prop_carry_bridge = None
                if self.mindcore_carry:
                    self.mindcore_carry.close()
                if pose_link:
                    transport.set_prop_pose_handler(None)
                    transport.set_drop_pose_handler(None)
                if footstep_io is not None:
                    transport.set_footstep_handler(None)
                self.stock_doors.close()
                await self.resident_audio.close()
                await stop_background_workers(workers)
                if pause_exit is not None:
                    pause_exit.close()
            return
        if self.mindcore_carry:
            self.mindcore_carry.bridge = bridge
        self.prop_carry_bridge = bridge
        pose_link = isinstance(transport, link.HostLink)
        if pose_link:
            transport.set_prop_pose_handler(self.receive_prop_pose)
        engine = bridge.process if isinstance(bridge.process, EmbeddedEngine) else None
        invites = (native_host_invitation.HostInvitationMailbox(
            bridge.directory, self.control.run, self.invite, engine=engine)
                   if self.fixtures and self.native_events and self.native_zones else None)
        heartbeat = asyncio.create_task(self.renew_native_scope(bridge)) if self.native_events else None
        world_updates = asyncio.create_task(self.relay_gameplay_changes(transport)) if pose_link else None
        footstep_io = (native_footsteps.HostFootsteps(self, bridge, transport)
                       if pose_link and self.native_guest and native_footsteps.enabled(bridge) else None)
        if footstep_io is not None:
            transport.set_footstep_handler(footstep_io.receive)
        weapon_shots = (asyncio.create_task(native_weapon_fire_view.relay(self, bridge, transport, footsteps=footstep_io))
                        if self.native_guest else None)
        loot_motion = (asyncio.create_task(native_stock_enemy_drops.relay_motion(self, bridge, transport))
                       if self.native_events else None)
        lean = (asyncio.create_task(native_avatar_lean.relay(self, bridge, transport))
                if pose_link and self.native_guest and native_avatar_lean.enabled(bridge) else None)
        if self.wipe_view_enabled:
            self.wipe_view = native_wipe_view.WipeView(bridge, self.control, "host")
        try:
            await self.run_session(bridge, transport, invites, pause_exit=pause_exit)
        finally:
            self.stock_doors.close()
            if self.smg_holds:
                await self.smg_holds.close()
            self.prop_carry_bridge = None
            if pose_link:
                transport.set_prop_pose_handler(None)
            if footstep_io is not None:
                transport.set_footstep_handler(None)
            for task in (heartbeat, world_updates, weapon_shots, loot_motion, lean):
                if task:
                    task.cancel()
            for task in (heartbeat, world_updates, weapon_shots, loot_motion, lean):
                if task:
                    with contextlib.suppress(asyncio.CancelledError):
                        await task
            if invites is not None:
                invites.close()
            if pause_exit is not None:
                pause_exit.close()
            if self.mindcore_carry:
                self.mindcore_carry.close()

    async def service_resident_placed_pickups(self, bridge):
        await self.resident_placed_pickups.reconcile(self, bridge)
        for press in bridge.resident_placed_pickup_presses(host=True):
            if len(self.resident_placed_inputs) < self.resident_placed_inputs.maxlen:
                self.resident_placed_inputs.append((self.zone_epoch, press))
        for _ in range(min(len(self.resident_placed_inputs), _NATIVE_REQUESTS_PER_PASS)):
            entry = self.resident_placed_inputs.popleft()
            epoch, (scope, area, pawn, source, class_path, sequence, auto_equip) = entry
            game = self.last_game
            if (epoch, scope, area, pawn) != (self.zone_epoch, game.get("save_scope"), game.get("map"),
                                              game.get("pawns", {}).get("local", {}).get("name")):
                continue
            if "host" in self.resident_placed_pickups.pending:
                self.resident_placed_inputs.appendleft(entry)
                break
            if self.resident_placed_pickups.blocked("host", source):
                self.resident_placed_inputs.append(entry)
                continue
            operation = uuid.uuid5(bridge.input_namespace, f"{epoch}:{scope}:placed-pickup:{sequence}").hex
            try:
                target = native_resident_placed_pickup.target(epoch, source, class_path, auto_equip=auto_equip)
                await self.resident_placed_pickups.claim(self, bridge, "host", target, operation)
            except (OSError, RuntimeError, ValueError) as error:
                if str(error) == native_resident_placed_pickup.BRIDGE_BUSY:
                    self.resident_placed_inputs.appendleft(entry)
                    break
                self.control.event("native_resident_placed_pickup_refused", operation_id=operation,
                                   reason=str(error), source=source)
        await self.resident_placed_pickups.refresh_respawns(self, bridge)

    async def service_resident_broker_station(self, bridge):
        for identity, sequence, station in bridge.resident_broker_presses(host=True):
            game = self.last_game
            if self.stopping or identity != (game.get("save_scope"), game.get("map"),
                                             game.get("pawns", {}).get("local", {}).get("name")):
                continue
            try:
                await native_broker.interact_resident(self, bridge, "host", f"{self.zone_epoch}|{station}")
            except (OSError, RuntimeError, ValueError) as error:
                self.control.event("native_resident_broker_station_refused", sequence=sequence, reason=str(error))

    async def service_resident_host_crates(self, bridge):
        game = self.last_game
        seat = (game.get("save_scope"), game.get("map"), game.get("pawns", {}).get("local", {}).get("name"))
        epoch = self.zone_epoch
        scope = (*seat, epoch)
        if self.resident_crate_seen[0] != scope:
            self.resident_crate_press = None
            self.resident_crate_seen = (scope, 0)
        incoming = bridge.resident_host_crate_presses()
        if (not self.native_loot_input or not self.resident_native_host or not all(scope)
                or self.stopping or self.transitioning or self.native_checkpoint_unsafe or self.party["wipe"]
                or self.party["players"].get("host", {}).get("downed") is not False or game.get("state") != "hosting"):
            return
        now = time.monotonic()
        for *owner, sequence, crate in incoming:
            if tuple(owner) == seat and sequence > self.resident_crate_seen[1]:
                self.resident_crate_seen = (scope, sequence)
                self.resident_crate_press = (sequence, crate, now + 1.)
        if not self.resident_crate_press:
            return
        sequence, crate, expires = self.resident_crate_press
        self.resident_crate_press = None
        if now >= expires:
            return
        operation = uuid.uuid5(uuid.NAMESPACE_OID,
                               f"{self.control.generation}:{epoch}:{seat[0]}:host-crate:{sequence}:{crate}").hex
        source = "resident_stock_input"
        try:
            if crate in self.party.get(native_loot.STATE_KEY, {}):
                await self.resident_crate_replenishment.require_resolved(self, bridge, crate)
                current = self.last_game
                if (self.zone_epoch != epoch or seat != (current.get("save_scope"), current.get("map"),
                        current.get("pawns", {}).get("local", {}).get("name"))):
                    return
            result = await native_loot.perform(
                self, bridge, "host", "open", crate, operation, defer_save=True, resident_press=sequence,
            )
            if result.get("native_loot_roll", {}).get("id") != operation:
                # A peer can submit the stock result before this local press reaches the ledger.
                raise party.RuleError("native_loot_crate_already_open")
        except (OSError, RuntimeError, ValueError) as error:
            if str(error) in ("native_loot_bridge_busy", native_loot.REPLENISHMENT_PENDING) and not self.native_checkpoint_unsafe:
                self.resident_crate_press = (sequence, crate, expires)
                return
            self.control.event("native_stock_crate_interaction_rejected", sequence=sequence,
                               operation_id=operation, crate=crate, input_source=source, reason=str(error))
        else:
            self.control.event("native_stock_crate_interaction", sequence=sequence, operation_id=operation,
                               crate=crate, entry="stock", input_source=source)

    async def service_resident_inventory_drops(self, bridge):
        await self.resident_drops.reconcile(self, bridge)
        game = self.last_game
        area, save_scope, epoch = game.get("map"), game.get("save_scope"), self.zone_epoch
        pawn = game.get("pawns", {}).get("local", {}).get("name")
        if not (area and pawn and save_scope and epoch and game.get("state") == "hosting"
                and not self.transitioning and not self.party["wipe"]):
            return
        metadata = "@".join((self.control.generation, epoch, save_scope, pawn))
        seat = (save_scope, area, pawn)
        if not native_world_loot.resident_scope(metadata, area):
            return

        for kind, scope, donor, sequence, target in bridge.resident_host_drop_births(area, epoch):
            if (scope, donor) == (save_scope, pawn):
                source_kind = {resident_drops.ENEMY_REPORT: "stock-enemy-drop",
                               resident_drops.BURIED_REPORT: "stock-buried-drop"}.get(kind, "stock-drop")
                operation = uuid.uuid5(bridge.input_namespace, f"{epoch}:{scope}:{source_kind}:{sequence}").hex
                self.resident_drop_inputs.append((seat, epoch, kind, operation, target))
        for _ in range(_NATIVE_REQUESTS_PER_PASS):
            if not self.resident_drop_inputs:
                break
            source, visit, kind, operation, target = self.resident_drop_inputs[0]
            if (source, visit) != (seat, epoch):
                self.resident_drop_inputs.popleft()
                continue
            try:
                await self.resident_drops.perform(self, bridge, "host", kind, target, operation)
            except party.RuleError as error:
                if str(error) == resident_drops.PENDING:
                    break
                outcome = json.loads(target)
                original = (outcome["actor"] if kind == resident_drops.REPORT else
                            native_guest_drop_record.stock_drop_reference(outcome["guid"]))
                try:
                    await bridge.command(resident_drops.RELEASE, epoch, original, area, metadata,
                                         timeout=1, update_status=False)
                except (OSError, RuntimeError, TimeoutError):
                    break
                self.control.event("native_resident_inventory_drop_refused", operation_id=operation, reason=str(error))
            self.resident_drop_inputs.popleft()

        for _, scope, donor, identity, motion, pose in bridge.resident_drop_motion(area, host_epoch=epoch):
            if (scope, donor) == (save_scope, pawn):
                if motion is None:
                    self.resident_drops.retire_original(self, "host", epoch, identity)
                else:
                    self.resident_drops.move(self, "host", epoch, identity, time.monotonic_ns(), motion, pose)
        for scope, owner_map, donor, target in bridge.resident_host_drop_presses():
            if (scope, owner_map, donor) != seat:
                continue
            try:
                action, claim = self.world_loot.claim_target(game, target)
                if action == native_guest_drop_record.PICKUP_ACTION:
                    operation = uuid.uuid5(bridge.input_namespace, f"{epoch}:stock-drop-claim:{target}").hex
                    await self.resident_drops.perform(self, bridge, "host", resident_drops.CLAIM,
                                                      f"{epoch}@{claim}", operation)
                elif action == native_world_loot.CRATE_CLAIM:
                    operation = uuid.uuid5(bridge.input_namespace, f"{epoch}:stock-crate-claim:{target}").hex
                    result = await native_loot.perform(
                        self, bridge, "host", "claim", native_loot.projected_claim_target(claim, target[1], epoch),
                        operation, defer_save=True, resident=True)
                    self.control.event("local_interaction", operation_id=operation, **result)
                    # The authoritative stock save was already updated by the claim.
                    # Retiring this visual actor never reapplies the item to any inventory.
                    current = self.last_game
                    try:
                        retired = await self.world_loot.retire_claim(bridge, current, target, resident=metadata)
                    except (OSError, RuntimeError, TimeoutError) as error:
                        self.control.event("native_world_loot_retirement_deferred", reason=str(error))
                    else:
                        if self.last_game is current:
                            self.last_game = retired
            except party.RuleError as error:
                if str(error) != resident_drops.PENDING:
                    self.control.event("native_resident_inventory_drop_refused", reason=str(error))
        self.resident_drops.schedule_stock_body(self, bridge)
        rows = self.resident_drops.view(self, "host")
        game = self.last_game
        rolls = native_loot.published_for_host(self, area)
        try:
            projected = await self.world_loot.sync(
                bridge, game, rolls, self.control.generation, epoch, active=True, resident=metadata, player_drops=rows,
                resident_drop_actors={key: row["local_actor"] for key, row in rows.items() if "local_actor" in row},
                resident_drop_motion={key: row["moving"] for key, row in rows.items() if "moving" in row})
        except (OSError, RuntimeError, TimeoutError, ValueError) as error:
            if self.world_loot.last_error != str(error):
                self.world_loot.last_error = str(error)
                self.control.event("world_loot_projection_unavailable", reason=str(error))
        else:
            if self.last_game is game:
                self.last_game = projected

    def _resident_transport_owns_checkpoint(self) -> bool:
        if not self.resident_native_host or self.last_game.get("state") != "hosting":
            return False
        area = self.last_game.get("map")
        if self.resident_matrix_mutating and (trip := native_matrix.pending(self.party)):
            return self.resident_matrix_mutating == trip["id"] and area == trip["source"]
        dream = native_dream.visit(self.party)
        if not dream:
            return False
        if dream["phase"] == "departing":
            return self.resident_dream_uncommitted == dream["id"] and area == dream["source"]
        verified = getattr(self, "resident_black_stone_checkpoint", None)
        return bool(verified and verified.visit == dream["id"] and area == dream["destination"] == BLACK_OCEAN
                    and verified.scope == self.native_request_visit())

    async def service_resident_transport(self, bridge, transport) -> None:
        requests = bridge.resident_transport_requests(self.last_game)
        if self.stopping or self.transitioning or self.party["wipe"]:
            return
        if matrix := native_matrix.pending(self.party):
            if (self.native_checkpoint_unsafe and self.resident_matrix_mutating != matrix["id"]
                    or time.monotonic() < getattr(self, "_resident_transport_retry_at", 0)
                    or self.travel_refusal(matrix["destination"], self.roles(),
                                           staying=matrix["destination"] == matrix["source"])):
                return
            self.transitioning = True
            try:
                result = await matrix_service.resume(self, bridge, transport, recovery=True)
                if not result["ok"]:
                    self._resident_transport_retry_at = time.monotonic() + 2
                    self.control.event("native_resident_transport_deferred", item="matrix", result=result)
            finally:
                self.transitioning = False
            return
        dream = native_dream.visit(self.party)
        if dream and (not self.native_checkpoint_unsafe or self._resident_transport_owns_checkpoint()):
            if time.monotonic() < getattr(self, "_resident_transport_retry_at", 0):
                return
            if dream["phase"] == "departing":
                if (self.last_game.get("state") != "hosting" or self.last_game.get("map") != dream["source"]
                        or self.party["players"]["host"]["downed"]
                        or self.travel_refusal(dream["destination"], self.roles())):
                    return
                self.transitioning = True
                self._resident_travel_source = self.zone_epoch, dream["source"]
                try:
                    result = await self.depart_dream(bridge, transport, recovery=True)
                finally:
                    self._resident_travel_source = None
                    self.transitioning = False
            else:
                try:
                    result = await self.advance_dream(bridge, transport)
                except (OSError, RuntimeError, ValueError) as error:
                    if self.stopping:
                        raise
                    result = {"ok": False, "error": str(error), "pending": True}
            if result is not None:
                if not result["ok"]:
                    self._resident_transport_retry_at = time.monotonic() + 2
                    self.control.event("native_resident_transport_deferred", item=dream["kind"], result=result)
                return
        if self.native_checkpoint_unsafe:
            return
        if trip := pending_cube(self.party):
            kind, pending = trip
            gate_map = pending["destination"]
            if kind == "blue" and gate_map not in self.allowed_maps:
                # After a restart, resume_blue verifies mounted destinations once the party is ready.
                gate_map = pending["source"]
            if (self.last_game.get("state") != "hosting" or self.last_game.get("map") != pending["source"]
                    or self.party["players"]["host"]["downed"]
                    or time.monotonic() < getattr(self, "_resident_transport_retry_at", 0)
                    or self.travel_refusal(gate_map, self.roles(), staying=gate_map == pending["source"])):
                return
            self.transitioning = True
            self._resident_travel_source = self.zone_epoch, pending["source"]
            resume = {"gold": self.resume_gold, "blue": self.resume_blue}.get(kind)
            if resume is None:
                resume = partial(self.resume_random_cube, cube=kind)
            try:
                result = await resume(bridge, transport, recovery=True)
                if not result["ok"]:
                    self._resident_transport_retry_at = time.monotonic() + 2
                    self.control.event("native_resident_transport_deferred", item=kind, result=result)
            finally:
                self._resident_travel_source = None
                self.transitioning = False
            return
        for kind, request in requests:
            handle = {"gold": self.activate_gold, "blue": self.activate_blue}.get(kind)
            if kind in native_dream.BASE_SECONDS:
                handle = partial(self.activate_stardust, kind=kind)
            if kind == "matrix":
                handle = partial(matrix_service.activate, self)
                request = native_matrix.MatrixRequest(request.sequence, request.source, request.pawn,
                                                      request.guid, request.entry)
            if kind in DRAW_CUBES:
                handle = partial(self.activate_random_cube, cube=kind)
            if handle is None:
                continue
            try:
                result = await handle(bridge, transport, request)
            except (OSError, RuntimeError, ValueError) as error:
                if self.stopping:
                    raise
                result = {"ok": False, "error": str(error)}
            self.control.event("native_resident_transport_request", item=kind, sequence=request.sequence,
                               source=request.source, guid=request.guid,
                               entry=request.action if kind == "matrix" else request.entry, result=result)
            if result.get("pending"):
                self._resident_transport_retry_at = time.monotonic() + 2
                break

    async def run_resident_host(self, bridge: Bridge, transport, *, pause_exit=None, native_input_wake=False) -> None:
        board = native_wire_board.WireBoardView(bridge, self.control) if self.wire_board_enabled else None

        def stock_input_ready():
            # Other collectors may have drained the native FIFO into the shared demultiplexer.
            return bridge.resident_host_crate_ready() or bridge.resident_placed_pickup_ready()

        async def end_session(_operation):
            return await self.end_session(bridge, transport)

        async def board_action(action, _operation, target):
            if action == native_board_contract.CATALOG:
                return await native_board_contract.catalog(self, bridge, "host", target)
            return await native_quest.action(self, bridge, "host", action, target)

        while not self.stopping:
            if bridge.process.poll() is not None:
                raise RuntimeError(f"Host game exited with code {bridge.process.returncode}")
            if native_input_wake and self.native_requests.empty():
                # Consume the last stock pulse before this pass drains its input.
                self.native_request_ready.clear()
            await self.observe(bridge, transport)
            if self.native_checkpoint_unsafe:
                # Only the scoped transport can finish its effects and commit this checkpoint.
                if self._resident_transport_owns_checkpoint():
                    await self.service_resident_transport(bridge, transport)
                if self.native_checkpoint_unsafe or self.stopping:
                    await self.service_requests(bridge, transport)
                    self.publish_host_status(transport, bridge)
                    if not self.stopping:
                        await bridge.wait_for_interaction(.25)
                    continue
            if self.party.get(native_loot.STATE_KEY):
                try:
                    await native_loot.retire_runtime_crates(self, bridge)
                except (OSError, ValueError, RuntimeError) as error:
                    self.control.event("native_runtime_loot_retirement_deferred", reason=str(error))
            self.stock_doors.settle(self, bridge.stock_door_confirmations())
            if self.pending_shop_trade is not None:
                await native_finite_shop.reconcile(self, bridge)
            if self.pending_board_contract is not None:
                await native_board_contract.reconcile(self, bridge)
            if self.resident_barter.pending:
                await self.resident_barter.reconcile(self, bridge)
            if self.mindcore_carry:
                self.mindcore_carry.maintain()
            if not self.stopping and self.native_loot_input:
                await self.service_resident_host_crates(bridge)
                try:
                    await self.resident_crate_replenishment.sync(self, bridge)
                except (OSError, ValueError, RuntimeError) as error:
                    self.control.event("native_loot_replenishment_unavailable", reason=str(error))
            if not self.stopping and self.last_game.get(resident_drops.CAPABILITY):
                await self.service_resident_inventory_drops(bridge)
            buried_pending = self.last_game.get("native_buried_birth_pending")
            if not self.stopping and self.party.get(native_resident_bags.LEDGER):
                await self.resident_bags.sync(self, bridge)
            if pause_exit is not None and not self.stopping:
                pawn = self.last_game.get("pawns", {}).get("local", {}).get("name")
                can_end = (not (self.transitioning or self.native_checkpoint_unsafe or self.party.get("wipe"))
                           and self.pending_board_contract is None
                           and not buried_pending
                           and not self.resident_placed_pickups.checkpoint_pending
                           and not self.resident_bags.pending
                           and not (self.resident_package_handoff.pending or self.resident_sealed_packages.pending)
                           and not (self.last_game.get(resident_drops.CAPABILITY) and self.resident_drops.pending)
                           and self.last_game.get("state") == "hosting" and pawn
                           and time.monotonic() - self.last_seen <= 1.5)
                scope = (self.control.generation, self.zone_epoch, pawn) if can_end else None
                await pause_exit.poll(scope, end_session)
            if not self.stopping:
                self.sync_native_health_limits()
                await self.project_guest_sprints(bridge)
                self.remember_resident_guest_states()
                if self.guest_inventory_snapshots.transfers:
                    self.guest_inventory_snapshots.expire()
                if self.last_game.get(native_resident_party.VISIT_ROW) or self.resident_party.visit:
                    self.resident_party.capture(self, bridge, bridge.resident_party_fatals())
                    if not self.resident_wipe.draft:
                        await self.resident_party.carry(self, bridge)
                    self.resident_party.host_presses(self, bridge, bridge.resident_party_presses())
                    await self.resident_party.project(self, bridge)
                await self.resident_sealed_packages.poll_host(self, bridge)
                await self.resident_package_handoff.poll(self, bridge)
                area = self.last_game.get("map")
                if area == native_lenny.AREA:
                    await native_lenny.observe(self, bridge, resident=True)
                elif area == native_spratt.AREA:
                    await native_spratt.observe(self, bridge, resident=True)
                if area in native_flood_jammer.OBJECTIVES:
                    await native_flood_jammer.observe(self, bridge, resident=True)
                if area == native_broker.BLACK_MARKET:
                    await self.service_resident_broker_station(bridge)
            if not self.stopping:
                await self.service_resident_placed_pickups(bridge)
                await self.service_guest_native_batch(bridge)
            if not self.stopping:
                # Keep XP readbacks behind admitted input but ahead of the checkpoint check.
                await self.resident_quest_rewards.settle(
                    self, bridge, input_pending=lambda: not self.native_requests.empty())
                # Leave stock checkpoint inputs in their queues while admitted guest
                # requests still need the current save and map.
                settlement_pending = (self.resident_quest_rewards.active or self.resident_barter.pending
                                      or self.pending_shop_trade is not None or self.pending_board_contract is not None)
                if (not self.native_checkpoint_unsafe and not settlement_pending and self.native_requests.empty()
                        and not self.resident_placed_pickups.checkpoint_pending and not buried_pending
                        and not self.resident_package_handoff.pending and not self.resident_sealed_packages.pending):
                    await self.service_native_rest_requests(bridge, transport)
                if (not self.stopping and not settlement_pending
                        and (self.native_requests.empty() or self.native_checkpoint_unsafe)
                        and not self.resident_placed_pickups.checkpoint_pending and not self.resident_drops.pending and not buried_pending
                        and not (self.resident_package_handoff.pending or self.resident_sealed_packages.pending)):
                    # A transport that already owns the checkpoint guard has to be
                    # able to resume before requests can drain.
                    await self.service_resident_transport(bridge, transport)
                    if not self.stopping and not self.native_checkpoint_unsafe and self.native_requests.empty():
                        await self.service_authored_zone_requests(bridge, transport)
                await self.service_requests(bridge, transport)
                if (not self.stopping and not settlement_pending and not self.native_checkpoint_unsafe
                        and not self.resident_placed_pickups.checkpoint_pending
                        and not buried_pending and not self.resident_package_handoff.pending
                        and (self.last_game.get(native_resident_wipe.CAPABILITY) or self.resident_wipe.draft)):
                    await self.resident_wipe.advance(self, bridge, transport)
                if board and not self.stopping and not self.native_checkpoint_unsafe:
                    await board.sync(self.last_game, self.zone_epoch,
                                     not self.transitioning and not self.party["wipe"], board_action)
                    await self.stock_quest_journal.refresh(self, bridge)
            if not self.stopping and not self.transitioning:
                self.voice_audio.observed(self.last_game, self.zone_epoch, resident=True)
                listener = self.last_game.get("pawns", {}).get("local", {}).get("name")
                self.resident_audio.poll(self, bridge, self.pickup_audio.frame(self.last_game, self.zone_epoch),
                    self.voice_audio.frame(self.last_game, self.zone_epoch, listener, host=True))
                await self.resident_avatar_view.sync(bridge, self.last_game, self.control.generation,
                    self.zone_epoch, self.avatar_looks.rows(self, host_look=False), party_hud.members(self, "host"))
            self.publish_host_status(transport, bridge)
            if not self.stopping:
                await bridge.wait_for_interaction(
                    .25, wake_event=self.native_request_ready,
                    wake_if=(stock_input_ready if native_input_wake else
                             bridge.resident_host_crate_ready if self.native_loot_input else None),
                )

    async def run_session(self, bridge: Bridge, transport, invites, *, pause_exit=None) -> None:
        wire_board = native_wire_board.WireBoardView(bridge, self.control) if self.wire_board_enabled else None
        package_journal = native_package_handoff_journal.Journal() if self.native_host_dig_live else None
        dig_settlement = native_host_dig_live.DigSettlement() if self.native_host_dig_live else None

        async def frozen_items(offset):
            return native_inventory_death.items(self, "host", offset)

        async def retain(operation, choices):
            return self.act("host", operation, "keep", None, retained=choices)

        async def end_session(_operation):
            return await self.end_session(bridge, transport)

        async def wire_action(action, _operation, target):
            if action == native_board_contract.CATALOG:
                specialists = native_wire_board.catalog_specialists(self.last_game.get("map"), target)
                return await native_board_contract.catalog(
                    self, bridge, "host", target, specialized=specialists,
                    excluded=native_quest.AUTHORED_BOARD_ACTIONS - specialists)
            if action == native_wire_quest.PREFLIGHT:
                return await native_wire_quest.preflight(self, bridge, "host")
            if action == native_mosby_tape.READINGS_PREFLIGHT:
                return await native_mosby_tape.preflight(self, bridge, "host", action, target)
            if action == native_prototype_drill.PREFLIGHT:
                return await native_prototype_drill.preflight(self, bridge, "host", action, target)
            if action in native_computer_board.PREFLIGHTS:
                return await native_computer_board.preflight(self, bridge, "host", spec=native_computer_board.PREFLIGHTS[action])
            if action in native_flood_jammer.PREFLIGHTS:
                return await native_flood_jammer.preflight(self, bridge, "host", native_flood_jammer.COMMANDS[action])
            if action == native_turret_photo.PREFLIGHT:
                return await native_turret_photo.preflight(self, bridge, "host")
            return await native_quest.action(self, bridge, "host", action, target)

        while not self.stopping:
            if bridge.process.poll() is not None:
                raise RuntimeError(f"Host game exited with code {bridge.process.returncode}")
            await self.observe(bridge, transport)
            self.stock_doors.settle(self, bridge.stock_door_confirmations())
            if self.mindcore_carry:
                self.mindcore_carry.maintain()
            if dig_settlement is not None:
                await dig_settlement.update(self, bridge)
            native_kill_volume.fence(self)
            if native_kill_volume.pending(self.last_game):
                self.refresh_native_zone_heartbeat(bridge, time.monotonic())
                self.publish_host_status(transport, bridge)
                await asyncio.sleep(.25)
                continue
            if pause_exit is not None:
                pawn = self.last_game.get("pawns", {}).get("local", {}).get("name")
                can_end = (not (self.stopping or self.transitioning or self.native_checkpoint_unsafe
                               or self.party.get("wipe")) and self.last_game.get("state") == "hosting"
                           and pawn and time.monotonic() - self.last_seen <= 1.5)
                scope = (self.control.generation, self.zone_epoch, pawn) if can_end else None
                await pause_exit.poll(scope, end_session)
                if self.stopping:
                    break
            self.sync_native_health_limits()
            await native_enemy_loot.observe(self, bridge)
            await native_stock_enemy_drops.observe(self, bridge, interaction_ready=self.native_request_ready.is_set)
            self.world_loot.observe_physics(self.party, self.last_game)
            try:
                await self.loose_pickups.refresh(self, bridge)
            except (OSError, RuntimeError) as error:
                self.control.event("native_loose_pickup_replenishment_unavailable", reason=str(error))
            world_version = self.last_game.get(native_world_loot.CAPABILITY, 0)
            world_items = world_version >= 1
            shared_pickups = world_version >= native_world_loot.SHARED_PICKUPS_VERSION
            if self.enemy_shell_view:
                with contextlib.suppress(OSError, RuntimeError):
                    snapshot = await self.enemy_shell_view.sync(
                        bridge, self.last_game, "hosting", self.zone_epoch, native_enemy_loot.shell_candidates(self),
                        present=not world_items,
                    )
                    if snapshot is not self.last_game:
                        self.last_game, self.last_seen = snapshot, time.monotonic()
            await native_flood_jammer.observe(self, bridge)
            await native_lenny.observe(self, bridge)
            await native_spratt.observe(self, bridge)
            if self.guest_regen and any(row["state"].startswith("mutation_unverified_")
                                        for row in self.last_game.get("native_guest_regen", {}).values()):
                self.native_checkpoint_unsafe = True
                raise RuntimeError("A stock guest regeneration update failed authority readback")
            if any(row["state"].startswith("mutation_unverified_")
                   for row in self.last_game.get("native_guest_sickness", {}).values()):
                self.native_checkpoint_unsafe = True
                raise RuntimeError("A stock guest sickness update failed authority readback")
            now = time.monotonic()
            if self.native_backend:
                self.deliver_native_deaths(bridge)
            if self.smg_holds:
                await self.smg_holds.settle(bridge)
            if self.melee_input:
                self.melee_input.observe()
            if self.native_zones:
                await self.service_native_zones(bridge, transport, now)
                if not self.stopping:
                    await self.advance_dream(bridge, transport)
            if self.native_loot_input:
                try:
                    await native_loot.retire_runtime_crates(self, bridge)
                    await native_loot.retire_replenished(self, bridge)
                except (OSError, ValueError, RuntimeError) as error:
                    self.control.event("native_loot_replenishment_unavailable", reason=str(error))
                try:
                    await native_loot.observe_powered_electronics(self, bridge)
                except (OSError, ValueError, RuntimeError) as error:
                    self.control.event("native_loot_electronic_power_unavailable", reason=str(error))
                try:
                    await native_loot.restore_key_unlocks(self, bridge)
                except (OSError, ValueError, RuntimeError) as error:
                    self.control.event("native_loot_key_restore_unavailable", reason=str(error))
            if self.guest_inventory_snapshots.transfers:
                self.guest_inventory_snapshots.expire()
            await self.service_guest_native_batch(bridge)
            if not self.stopping:
                if not self.transitioning:
                    with contextlib.suppress(OSError, RuntimeError, TimeoutError):
                        self.last_game = await native_player_avatar.project_host(self, bridge)
                    with contextlib.suppress(OSError, RuntimeError, TimeoutError):
                        await self.project_guest_sprints(bridge)
                with contextlib.suppress(OSError, RuntimeError, TimeoutError):
                    beams = native_flashlight.peer_frame(self)
                    self.last_game = await native_flashlight.project_peers(bridge, self.last_game, beams, self.zone_epoch)
            if self.host_camera_input and not self.stopping and not self.native_checkpoint_unsafe:
                await self.host_camera_input.sync(self, bridge)
            if wire_board and not self.stopping and not self.native_checkpoint_unsafe:
                snapshot = await wire_board.sync(self.last_game, self.zone_epoch,
                                                 not self.transitioning and not self.party["wipe"], wire_action)
                if snapshot is not self.last_game:
                    self.last_game, self.last_seen = snapshot, time.monotonic()
            if self.native_loot_input:
                area, epoch = self.last_game.get("map"), self.zone_epoch
                intents = self.crate_intents.take(self.last_game, bridge.native_crate_inputs())
                for sequence, crate, entry, source in intents:
                    if (self.stopping or self.native_checkpoint_unsafe or self.transitioning
                            or (self.last_game.get("map"), self.zone_epoch) != (area, epoch)):
                        break
                    operation = uuid.uuid5(uuid.NAMESPACE_OID, f"{self.control.generation}:{epoch}:host-crate:{sequence}:{crate}").hex
                    try:
                        await native_loot.perform(self, bridge, "host", "open", crate, operation, pried=entry == "pried",
                                                  defer_save=True)
                        self.control.event("native_stock_crate_interaction", sequence=sequence, operation_id=operation,
                                           crate=crate, entry=entry, input_source=source)
                    except (OSError, ValueError, RuntimeError) as error:
                        self.control.event("native_stock_crate_interaction_rejected", sequence=sequence, crate=crate,
                                           input_source=source, reason=str(error))
            await self.stock_drop_input.poll(self, bridge)
            for operation_id, target in bridge.interactions():
                if self.stopping or self.native_checkpoint_unsafe:
                    break
                try:
                    if world_loot := native_world_loot.target_parts(target):
                        action, claim = self.world_loot.claim_target(self.last_game, world_loot)
                        if target.endswith(":heard"):
                            self.pickup_playback.remember_preview(
                                self.control, self.last_game["map"], self.zone_epoch, self.control.generation, operation_id)
                        if action == native_world_loot.ENEMY_CLAIM:
                            result = await native_enemy_loot.claim(self, bridge, "host", claim, operation_id)
                        elif action == native_stock_enemy_drops.CLAIM:
                            result = await native_stock_enemy_drops.claim(self, bridge, "host", claim, operation_id)
                        elif action == native_guest_drop.RECLAIM:
                            async with self.smg_holds.lock if self.smg_holds is not None else contextlib.nullcontext():
                                result = await native_guest_drop.perform(self, bridge, "host", action, claim, operation_id)
                        else:
                            result = await native_loot.perform(self, bridge, "host", "claim", claim, operation_id,
                                                               defer_save=True)
                        self.control.event("local_interaction", operation_id=operation_id, **result)
                        try:
                            if action == native_world_loot.CRATE_CLAIM:
                                self.last_game = await self.world_loot.present_host_claim(
                                    self, bridge, world_loot, operation_id, result)
                            else:
                                self.last_game = await self.world_loot.retire_claim(bridge, self.last_game, world_loot)
                        except (OSError, RuntimeError) as error:
                            self.control.event("native_world_loot_retirement_deferred", reason=str(error))
                    elif stack_drop := native_guest_drop_projection.target_parts(target):
                        async with self.smg_holds.lock if self.smg_holds is not None else contextlib.nullcontext():
                            result = await self.stack_drop_projection.reclaim_host(self, bridge, operation_id, stack_drop)
                        self.control.event("local_interaction", operation_id=operation_id, **result)
                    elif native_loose_pickup.target_path(target):
                        result = await native_loose_pickup.claim(self, bridge, "host", target, operation_id, local_input=True)
                        self.control.event("local_interaction", operation_id=operation_id, **result)
                    elif target in native_authored_pickup.SOURCES:
                        await native_authored_pickup.claim(self, bridge, "host", target, operation_id, local_input=True)
                    elif target == native_subway_valve.INPUT:
                        await native_subway_valve.activate(self, bridge, "host", self.zone_epoch)
                    elif native_enemy_shells.target_parts(target):
                        await native_enemy_loot.claim(self, bridge, "host", target, operation_id)
                    elif target:
                        await native_inventory_death.recover(self, bridge, "host", target, operation_id)
                    else:
                        try:
                            self.act("host", operation_id, "interact", None)
                        except party.RuleError as error:
                            bag = native_inventory_death.nearby_bag(self, "host") if str(error) == "no_interaction_in_range" else None
                            if not bag:
                                raise
                            await native_inventory_death.recover(self, bridge, "host", bag, operation_id)
                except (ValueError, OSError, RuntimeError) as error:
                    self.control.event("interaction_rejected", operation_id=operation_id, reason=str(error))
                    if world_loot and bridge.local_bridge is not None and not self.stopping:
                        with contextlib.suppress(OSError, RuntimeError):
                            await bridge.command("native-pickup-cancel-preview", target, timeout=.75, update_status=False)
            self.last_game = await self.pickup_playback.sync(
                bridge, self.control, self.last_game, self.pickup_audio.frame(self.last_game, self.zone_epoch),
                self.zone_epoch, self.control.generation)
            if not self.transitioning:
                self.voice_audio.observed(self.last_game, self.zone_epoch)
                listener = self.last_game.get("pawns", {}).get("local", {}).get("name")
                frame = self.voice_audio.frame(self.last_game, self.zone_epoch, listener, host=True)
                self.last_game = await self.voice_playback.sync(bridge, self.control, self.last_game, frame, self.zone_epoch)
            try:
                if not shared_pickups:
                    await self.stack_drop_projection.sync_host(self, bridge)
            except (OSError, RuntimeError) as error:
                reason = str(error)
                if self.stack_drop_projection.last_error != reason:
                    self.stack_drop_projection.last_error = reason
                    self.control.event("stock_drop_projection_unavailable", reason=reason)
            if self.native_loot_input or world_items:
                can_project = not (self.stopping or self.transitioning or self.party.get("wipe")
                                   or self.native_checkpoint_unsafe)
                rolls = native_loot.published(self.party.get(native_loot.STATE_KEY, {}), self.last_game.get("map"),
                                              game=self.last_game)
                try:
                    snapshot = await self.world_loot.sync(
                        bridge, self.last_game, rolls, self.control.generation, self.zone_epoch,
                        active=can_project,
                        enemy_frame=native_enemy_loot.shell_frame(self) if world_items else None,
                        enemy_rolls=self.party.get(native_enemy_loot.STATE_KEY),
                        stock_enemy_drops=self.stock_drop_publication.frame(
                            self.party, self.last_game, pinned=self.world_loot.moving),
                        player_drops=native_guest_drop.visible_drops(self.party, self.last_game.get("map"))
                        if shared_pickups else None,
                    )
                    if snapshot is not self.last_game:
                        self.last_game, self.last_seen = snapshot, time.monotonic()
                except (OSError, RuntimeError) as error:
                    if self.world_loot.last_error != str(error):
                        self.world_loot.last_error = str(error)
                        self.control.event("world_loot_projection_unavailable", reason=str(error))
            await self.service_requests(bridge, transport)
            if invites is not None:
                active = (not (self.stopping or self.transitioning or self.native_checkpoint_unsafe or self.party.get("wipe"))
                          and time.monotonic() - self.last_seen <= 1.5
                          and self.last_game.get("native_host_invite_journal") is not None)
                invites.poll(self.control.generation, self.zone_epoch, active)
            if package_journal is not None:
                await package_journal.poll(self, bridge)
            if not self.stopping:
                await self.settle_wipe(bridge, transport)
                if self.wipe_view:
                    snapshot = await self.wipe_view.sync(self.last_game, self.public_gameplay()["wipe"], frozen_items, retain)
                    if snapshot is not self.last_game:
                        self.last_game, self.last_seen = snapshot, time.monotonic()
                await self.apply_pending_spawns(bridge)
                await self.project_gameplay(bridge)
            self.stock_doors.settle(self, bridge.stock_door_confirmations())
            self.publish_host_status(transport, bridge)
            await bridge.wait_for_interaction(
                .25, wake_event=None if self.native_checkpoint_unsafe else self.native_request_ready,
            )

    async def relay_gameplay_changes(self, transport) -> None:
        resident = self.resident_native_host
        updates_failed = poses_failed = False
        async for _ in link.network_ticks():
            if self.stopping:
                return
            try:
                self.publish_gameplay_change(transport)
            except (OSError, RuntimeError, ValueError, *_REQUEST_HANDLER_ERRORS) as error:
                if not resident:
                    raise
                if not updates_failed:
                    report_fault(self.control, "host_world_update_retry", error, lane="gameplay-change")
                updates_failed = True
            else:
                updates_failed = False
            if resident:
                try:
                    self.relay_stock_drop_motion(transport)
                except (OSError, RuntimeError, ValueError, *_REQUEST_HANDLER_ERRORS) as error:
                    if not poses_failed:
                        report_fault(self.control, "host_world_update_retry", error, lane="drop-motion")
                    poses_failed = True
                else:
                    poses_failed = False

    def relay_stock_drop_motion(self, transport) -> None:
        if not (samples := self.resident_drops.take_motion(self.zone_epoch)):
            return
        positions = self.native_observer_positions(time.monotonic())

        def frames_for(guest_id):
            identity = self.authenticated_guest(guest_id)
            if identity is None:
                return ()
            character = identity[1]
            return resident_drops.drop_pose_view(samples, character, positions.get(character))

        transport.send_drop_poses(frames_for, lambda guest_id: self.authenticated_guest(guest_id) is not None)

    def native_observer_positions(self, now, *, seats=None):
        if now - self.last_seen > .5:
            return {}
        if seats is None:
            seats = self.native_recipients()
        pawns = self.last_game.get("pawns", {})
        positions = {}
        for character, member in seats.items():
            pawn = pawns.get(member["alias"], {})
            if (member["connected"] and pawn.get("name") == member["pawn"]
                    and native_guest_drop_record.valid_position(position := pawn.get("location"))):
                positions[character] = position
        return positions

    def publish_gameplay_change(self, transport) -> None:
        game, epoch = self.last_game, self.zone_epoch
        if (self.stopping or self.transitioning or self.native_checkpoint_unsafe
                or game.get("state") != "hosting" or not isinstance(transport, link.HostLink)
                or not isinstance(epoch, str) or not party.REQUEST_ID.fullmatch(epoch)
                or not self.game_link_connected(transport)):
            return
        scope = game.get("map"), epoch
        _, doors = self.stock_doors.current_rows(game, epoch)
        door_flags = {actor: (row["open"], row["locked"], row["broken"]) for actor, row in doors.items()}
        switch_flags = {actor: (row["powered"], row.get("lamp"), row["lights"])
                        for actor, row in game.get(native_stock_switch.KEY, {}).items()}
        if scope != self.gameplay_change_scope:
            self.gameplay_change_quest_sources = frozenset()
            self.gameplay_change_world_rosters: dict[str, tuple[str, ...]] = {}
            self.gameplay_change_cue_serial = 0
        if (placements := game.get(native_loose_pickup.QUEST_SOURCES)) is not None:
            self.gameplay_change_quest_sources = placements.keys()
        breakables = (self.destructible_roster.observe(game, epoch) if self.resident_native_host
                      else game.get(native_destructibles.KEY))
        fixed = self.fixed_explosive_roster.snapshot(game, epoch) if self.resident_native_host else None
        if self.resident_native_host:
            if breakables is not None:
                self.gameplay_change_world_rosters[native_destructibles.OVERFLOW_KEY] = tuple(
                    self.destructible_roster.overflow or ())
                self.gameplay_change_world_rosters[native_destructibles.RETIRED_KEY] = tuple(self.destructible_roster.retired)
        for key, rows in ((native_destructibles.KEY, breakables),
                          (native_anomaly_effects.ACID_POOLS, game.get(native_anomaly_effects.ACID_POOLS)),
                          (native_anomaly_effects.MOBILE_CANISTERS, game.get(native_anomaly_effects.MOBILE_CANISTERS))):
            # A missing observation leaves the last roster in place.
            if rows is not None:
                self.gameplay_change_world_rosters[key] = tuple(rows)
        # A missing census preserves the last observed set. Only visibility edges
        # need an early snapshot. Motion continues on its normal cadences.
        visible_drops = frozenset(drop_id for drop_id, row in self.party.get(native_guest_drop_record.STATE, {}).items()
                                  if row["map"] == scope[0] and row["claim_id"] is None)
        journal = self.stock_quest_journal.frame(*scope) if self.resident_native_host else None
        if self.resident_native_host:
            self.voice_audio.observed(game, epoch, resident=True)
        voice_revision = self.voice_audio.revision if self.resident_native_host else 0
        avatar_rows = self.avatar_looks.source_rows(self) if self.resident_native_host else {}
        wipe_state = self.resident_wipe.signature() if game.get(native_resident_wipe.CAPABILITY) else None
        state = (door_flags, switch_flags, self.party.get(native_loot.STATE_KEY, {}), journal, wipe_state,
                 game.get("native_wallet"), game.get(native_wallet.DEBT_STATUS), game.get(native_wallet.ESCAPE_STATUS),
                 game.get(native_stock_reputation.STATUS),
                 game.get(native_finite_shop.STOCK_REVISION), self.world_loot.moving_ids(*scope),
                 self.party.get(native_loose_pickup.STATE, {}),
                 game.get(native_loose_pickup.RESPAWN_HIDDEN, ()), self.gameplay_change_quest_sources, visible_drops,
                 voice_revision, game.get(native_mushrooms.KEY), game.get(native_flood_jammer.RESIDENT_STATE) == "hidden",
                 tuple(self.gameplay_change_world_rosters.items()), fixed)
        earned = self.resident_quest_rewards.earned if self.resident_native_host else {}
        receipts = {
            character: (tuple(self.guest_wallet_receipts.get(character, ())),
                        self.guest_pickup_revisions.get(character), earned.get(character))
            for character in self.guest_wallet_receipts.keys() | self.guest_pickup_revisions.keys() | earned.keys()
        }
        # Recent cues are repeated in status until expiry. Only a new serial
        # needs an early snapshot.
        new_cues = [cue[0] for cue in game.get(native_anomaly_effects.KEY, ())
                    if cue[0] > self.gameplay_change_cue_serial]
        origins = game.get(native_anomaly_effects.CUE_ORIGINS, {})
        cue_pawns = {origins.get(serial) for serial in new_cues}
        shared_changed = state != self.gameplay_change_state
        if scope == self.gameplay_change_scope and (
                shared_changed or new_cues
                or receipts != self.gameplay_change_receipts or avatar_rows != self.gameplay_change_avatar_rows):
            # Guests still fetch the authorized snapshot. A lost notice only delays that fetch.
            if shared_changed or None in cue_pawns:
                transport.send_gameplay_change(epoch)
            else:
                previous_receipts = self.gameplay_change_receipts
                changed_receipts = {character for character in receipts.keys() | previous_receipts.keys()
                                    if receipts.get(character) != previous_receipts.get(character)}
                previous_looks = self.gameplay_change_avatar_rows
                changed_looks = {seat for seat in avatar_rows.keys() | previous_looks.keys()
                                 if avatar_rows.get(seat) != previous_looks.get(seat)}
                recipients = self.native_recipients() if cue_pawns and self.native_guest else {}

                def affected_guest(guest_id: str) -> bool:
                    if (identity := self.authenticated_guest(guest_id)) is None:
                        return False
                    character = identity[1]
                    # The viewer's own appearance is absent from their snapshot.
                    pawn = recipients.get(character, {}).get("pawn")
                    return character in changed_receipts or bool(changed_looks - {character} or cue_pawns - {pawn})

                transport.send_gameplay_change(epoch, allowed=affected_guest)
        self.gameplay_change_scope, self.gameplay_change_state = scope, state
        self.gameplay_change_avatar_rows = avatar_rows
        self.gameplay_change_receipts = receipts
        self.gameplay_change_cue_serial = max(new_cues, default=self.gameplay_change_cue_serial)

    def publish_host_status(self, transport, bridge):
        linked = self.game_link_connected(transport)
        if not self.control.gameplay_status_due(self.stopping, linked, self.zone_epoch, self.awaiting_zone_guest,
                                                self.last_game.get("map"), self.last_game.get("state")):
            return
        self.control.status(active=not self.stopping, role="host", state="hosting", game=self.last_game,
                            endpoint={"address": self.bind, "port": self.port},
                            campaign=self.store.status(), gameplay=self.public_gameplay(),
                            wipe_progress=self.resident_wipe.progress(),
                            zone_epoch=self.zone_epoch, awaiting_zone_guest=self.awaiting_zone_guest,
                            link_connected=linked,
                            native_inventory_checkpoint_pending=(self.pending_host_save is not None
                                                                 or bool(self.pending_guest_saves)),
                            transport=transport.statistics() if isinstance(transport, link.HostLink) else {},
                            local_status_source=bridge.status_source,
                            local_bridge="memory" if bridge.local_bridge is not None else "file")


def _embedded_features(work: Path, headless: bool, internal_port: int | None, options: dict, *,
                       resident: bool = False, unified: bool = False) -> dict[str, str | None]:
    startup = os.environ.get("SILVERFISH_COOP_EMBEDDED_STARTUP")
    pause_fixture = os.environ.get("SILVERFISH_COOP_PAUSE_FIXTURES") == "1"
    title_fixture = resident and os.environ.get("SILVERFISH_COOP_TITLE_FIXTURES") == "1"
    direct_join = resident and os.environ.get("SILVERFISH_COOP_TITLE_DIRECT_JOIN") == "1"
    expected = game_environment(work, headless, internal_port, embedded_engine=True, embedded_startup=startup,
                                pause_fixture=pause_fixture, title_fixture=title_fixture, resident_title=resident,
                                resident_direct_join=direct_join, unified_title=unified, **options)
    return {name: expected.get(name) for name in os.environ.keys() | expected.keys()
            if name.startswith("SILVERFISH_COOP_") and name not in (BRIDGE_ENV, OPT_IN_ENV)}


async def _acquire_embedded_game(work: Path, directory: Path, role: str, headless: bool,
                                 internal_port: int | None, options: dict) -> EmbeddedEngine:
    conditions = _embedded_features(work, headless, internal_port, options)
    return await EmbeddedEngine.acquire(work, directory, role=role, internal_port=internal_port,
                                        required_env=conditions)


async def _stop_session_game(transport, process, embedded: EmbeddedEngine | None, *, guest_left=False) -> None:
    if guest_left and embedded is not None:
        try:
            await embedded.release()
        finally:
            if transport:
                await transport.close()
        return
    try:
        if transport:
            await transport.close()
    finally:
        if embedded is not None:
            await embedded.release()
            if embedded.internal_port is not None:
                async with asyncio.timeout(5):
                    while await asyncio.to_thread(owns_udp_port, embedded.pid, embedded.internal_port):
                        await asyncio.sleep(0.1)
        elif process:
            await stop_game(process)


def _host_stage_options(work: Path, native_guest: bool, native_zones: bool) -> dict:
    scoped = native_guest and native_zones
    return dict(native_loot_input=scoped and (lua_free_native_stage(work) or staged_script(work, "native_loot_crate_input.lua")),
                native_wipe_view=scoped and staged_script(work, "native_wipe_view.lua"),
                host_camera_input=scoped and staged_script(work, "native_host_camera.lua"))


def _staged_held_fire(work: Path) -> bool:
    return (staged_script(work, "native_guest_smg_hold.lua", "held-fire-command.tsv")
            and staged_script(work, "native_guest_primary_input.lua", "native-guest-held-fire-intent"))


def _staged_cqc_loot(work: Path) -> bool:
    return (staged_script(work, "native_enemy_loot.lua", "native-enemy-loot-cqc-capability")
            and staged_script(work, "native_enemy_loot_registry.lua", "refinery-cqc-v1")
            and staged_script(work, "guest_save.lua", "native-guest-bind-exact"))


def _host_save_options(work: Path, profile: native_host_save.Profile, native_guest: bool, authored: bool
                       ) -> tuple[bool, native_host_save.Profile | None]:
    persist_guest = native_guest and staged_script(work, "guest_save.lua", "native-guest-save-frame")
    native_profile = profile if (authored or persist_guest) and staged_script(work, "native_host_save.lua") else None
    return persist_guest, native_profile


def _host_dig_available(work: Path, authored: bool, persist_guest: bool, native_profile: native_host_save.Profile | None) -> bool:
    return bool(authored and persist_guest and native_profile and
                staged_script(work, "native_host_dig_live.lua", "SilverfishRenewNativeHostDigScope"))


def require_recovery_checkpoint(checkpoint: dict, expected: tuple[str, int]) -> None:
    identity, revision = expected
    if checkpoint["campaign_id"] != identity or checkpoint["revision"] < revision:
        raise ValueError("The interrupted campaign checkpoint has changed")


def _require_resident_host_checkpoint(profile: Path, checkpoint: dict, *, expected=None) -> None:
    if expected is not None:
        require_recovery_checkpoint(checkpoint, expected)
    world = checkpoint["world"]
    storage = native_host_save.checkpoint_profile(profile, checkpoint)
    area = world.get("map")
    # Catalogue and cloud operations read scoped save metadata. Hosting checks
    # the mounted World on the game thread before opening an unlisted map.
    if (not isinstance(storage, native_host_save.SaveScope) or type(world.get("native_host_save")) is not dict
            or not isinstance(area, str) or (area not in AUTHORED_MAPS | EXPANDED_MAPS | PLAYTEST_MAPS
                                             and not native_map_preflight.valid_campaign_package(area))):
        raise CampaignFormatError("The selected campaign lacks a qualified scoped host save")


def menu_host_checkpoint(directory: Path, *, profile: Path | None = None, require_scoped: bool = False) -> dict | None:
    profile = directory / "game-user" if profile is None else profile

    def verify(checkpoint):
        if require_scoped:
            _require_resident_host_checkpoint(profile, checkpoint)
        native_host_save.verify_checkpoint(profile, checkpoint)

    return CampaignStore.read_existing(
        directory / "save", verify_world=verify_travel_checkpoint, verify_checkpoint=verify,
        max_read_bytes=CHECKPOINT_MAX_BYTES if require_scoped else None,
    )


def menu_host_start(directory: Path, *, profile: Path | None = None, require_scoped: bool = False) -> tuple[str, str]:
    checkpoint = menu_host_checkpoint(directory, profile=profile, require_scoped=require_scoped)
    area = checkpoint["world"].get("map") if checkpoint else None
    return ("resume", area) if area else ("wanderer", OBSERVATORY)


async def _stock_creator_launch(bridge, control, port: int, storage: native_host_save.SaveScope):
    slot = "SFCoopLive_" + uuid.uuid4().hex
    game = await bridge.command("native-stock-creator", slot, str(port))
    while True:
        receipt = game.get("native_stock_creator", {})
        if receipt.get("working_slot") != slot or receipt.get("state") == "failed":
            raise RuntimeError("The stock character creator could not finish the scoped campaign")
        if receipt["state"] == "cancelled":
            return None
        if receipt["state"] == "verified":
            if (game.get("state"), game.get("map"), game.get("save_scope")) != (
                    "hosting", receipt.get("map"), storage.id):
                raise RuntimeError("The stock creator did not start an authoritative session")
            working_save = native_host_save.directory(storage) / f"{slot}.sav"
            if not working_save.is_file() or working_save.resolve() != working_save:
                raise RuntimeError("The stock creator did not write its scoped save")
            return game
        control.status(active=True, role="host", state="character_creation", game=game)
        sequence = game["sequence"]
        game = await bridge.wait_for(lambda frame: frame["sequence"] > sequence, timeout=15)


async def host_game(work: Path, directory: Path, bind: str, port: int, headless: bool,
                    fixtures: bool = False, death_rules: dict | None = None, *,
                    native_events: bool = False, native_guest: bool = False, native_zones: bool = False,
                    native_zone_walls: bool = False, start_zone: str | None = None, max_guests: int = 1,
                    expanded_zones: bool = False, native_shop_view: bool = False,
                    extraction: tuple[int, bool, bool] | None = None, guest_regen: bool = False,
                    guest_sickness: bool = False, start_preset: str | None = None, world_seed: int | None = None, guest_mre: bool = False,
                    difficulty: str | None = None,
                    guest_held_fire: bool = False, native_dead_bridge_enemy_loot: bool = False,
                    guest_melee_canary: bool = False, host_dig_live_fixture: bool = False,
                    embedded_port: int | None = None, runtime_listener: bool = False,
                    resident_engine: EmbeddedEngine | None = None, direct_password: str | None = None,
                    stock_creator: bool = False, resume_existing: bool = False,
                    expected_checkpoint: tuple[str, int] | None = None,
                    steam_session=None, steam_access: str | None = None, friendly_fire: bool = False) -> None:
    configure_friendly_fire = native_events and staged_script(work, "native_death.lua", "native-friendly-fire-rule")
    if steam_session is not None and (bind != "127.0.0.1" or steam_access not in ("invite", "friends", "public")):
        raise ValueError("Steam hosting requires a local listener and a Steam lobby access mode")
    if (expected_checkpoint is not None and not resume_existing
            or resume_existing and (resident_engine is None or stock_creator or start_preset)):
        raise ValueError("Resume requires the resident campaign and its existing checkpoint")
    if resident_engine is not None:
        if (embedded_port is not None or resident_engine.internal_port is None
                or resident_engine.session_directory != directory):
            raise ValueError("The resident title does not own this campaign profile")
        embedded_port = resident_engine.internal_port
    resident_native = bool(resident_engine is not None and resident_engine.bridge.resident_host_native_status)
    if friendly_fire and not (resident_native or configure_friendly_fire):
        raise ValueError("Friendly fire requires the current native co-op damage hooks")
    if resident_native and (start_preset or extraction is not None):
        raise ValueError("The native Host worker uses the rules from the stock character creator or saved campaign")
    if stock_creator and (resident_engine is None or start_preset or start_zone or extraction is not None
                          or not resident_native and not staged_script(work, "native_stock_creator.lua")):
        raise ValueError("Start a new resident campaign to use the stock character creator")
    if embedded_port is not None and (type(embedded_port) is not int or not 1 <= embedded_port <= 65535
                                      or port == embedded_port or not (native_events and native_guest and native_zones)):
        raise ValueError("Embedded hosting requires a staged native campaign and a distinct private game port")
    if start_zone == GOLD_NEXUS or start_zone in native_dream.PROFILES:
        raise ValueError("Enter this destination through its required host transport item")
    if world_seed is not None and (start_preset is None or type(world_seed) is not int or not 1 <= world_seed <= 999_999):
        raise ValueError("The stock start preset accepts a world seed from 1 to 999999")
    if difficulty is not None and (start_preset != "wanderer" or difficulty not in native_host_save.STOCK_START_MODES):
        raise ValueError("Choose stock rules for a new Wanderer campaign")
    if start_preset is not None and (start_preset != "wanderer" or start_zone not in (None, OBSERVATORY)
                                     or extraction is not None or not native_guest or not native_zones or not staged_script(work, "native_fresh_campaign.lua")):
        raise ValueError("The stock Wanderer preset requires a fresh native Observatory campaign")
    game_build = staged_build(work)
    native_backend = native_death_backend(work)
    stage_options = _host_stage_options(work, native_guest, native_zones)
    native_loot_input = stage_options["native_loot_input"]
    if native_dead_bridge_enemy_loot and not (native_loot_input and native_backend == "cpp" and _staged_cqc_loot(work)):
        raise ValueError("Stock placed CQC enemy loot requires the current native co-op stage")
    broker_input = native_guest and native_zones and staged_script(work, "native_broker_input.lua")
    wipe_view_enabled = stage_options["native_wipe_view"]
    wire_board_enabled = native_guest and native_zones and (
        lua_free_native_stage(work) or staged_script(work, "native_wire_board.lua"))
    dialogue_enabled = native_guest and native_zones and staged_script(work, "native_dialogue.lua")
    mosby_dialogue_enabled = dialogue_enabled and staged_script(work, "native_dialogue_mosby.lua")
    shopkeep_dialogue_enabled = dialogue_enabled and staged_script(work, "native_dialogue_shopkeep.lua", "ShopKeep_Shop")
    mama_dialogue_enabled = (dialogue_enabled and staged_script(work, "native_dialogue_mama.lua", "Trade_Mamma")
                             and staged_script(work, "native_borough_barter.lua", "SilverfishTradeNativeBoroughMama"))
    sewer_dialogue_enabled = (dialogue_enabled and staged_script(work, "native_dialogue_sewer.lua", "Trade_Sewer")
                              and staged_script(work, "native_sewer_barter.lua"))
    mosby_station_enabled = bool(native_guest and native_zones and expanded_zones and staged_script(work, "native_mosby_station_view.lua"))
    mindcore_view_enabled = bool(native_guest and native_zones and expanded_zones and native_backend == "cpp"
                                 and staged_script(work, "native_mindcore_view.lua", "SilverfishSetNativeMindCoreInput"))
    host_camera_input = stage_options["host_camera_input"]
    native_guest_controls = native_guest and native_zones and staged_guest_controls(work)
    if guest_melee_canary and not (headless and fixtures and native_guest and native_zones and native_backend == "cpp"
                                  and staged_script(work, "native_guest_melee.lua", "SilverfishStartNativeGuestMeleeCanary")):
        raise ValueError("The Old Pipe animation canary requires the current staged headless native co-op bridge")
    if guest_held_fire and not (native_guest_controls and _staged_held_fire(work)):
        raise ValueError("Stock held fire requires the current native guest controls stage")
    if guest_regen and not staged_script(work, "native_guest_regen.lua"):
        raise ValueError("Restage the native host to enable stock guest regeneration")
    if guest_sickness and not staged_script(work, "native_guest_sickness.lua"):
        raise ValueError("Restage the native host to enable stock guest sickness")
    if guest_mre and not (native_guest and native_zones and staged_script(work, "native_guest_mre.lua", "SilverfishUseNativeGuestMeal")):
        raise ValueError("Stage the native campaign guest MRE bridge before enabling it")
    if native_events and native_backend != "cpp":
        raise ValueError("--native-events requires the staged C++ lab")
    if native_guest and not native_events:
        raise ValueError("--native-guest requires the staged C++ event scope (--native-events)")
    if host_dig_live_fixture and not (headless and fixtures and native_guest and native_zones):
        raise ValueError("The live stock dig input fixture requires a headless native co-op host with fixtures")
    if type(max_guests) is not int or not 1 <= max_guests <= 4:
        raise ValueError("The staged host accepts one to four guests")
    if max_guests > 1 and not (native_guest and native_zones):
        raise ValueError("Multiple guests require the staged --native-guest and --native-zones scopes")
    if expanded_zones and not (native_zones and (resident_native or staged_script(work, "authored_zone_maps.lua")
                               and (not native_zone_walls or staged_script(work, "authored_wall_routes.lua")))):
        raise ValueError("Expanded stock routes require --native-zones and the current stage")
    profile = resident_engine.profile if resident_engine is not None else directory / "game-user"
    save_directory = directory / "save"
    if resume_existing and save_directory.resolve(strict=True) != save_directory:
        raise ValueError("The selected campaign save directory has changed")

    def verify_checkpoint(checkpoint):
        if resident_engine is not None and checkpoint["world"]:
            _require_resident_host_checkpoint(profile, checkpoint)
        native_host_save.verify_checkpoint(profile, checkpoint)

    with Control(directory / "run", resident=resident_engine is not None and not headless) as control, CampaignStore(
        save_directory, verify_world=verify_travel_checkpoint,
        verify_checkpoint=verify_checkpoint,
        require_existing=resume_existing,
        verify_initial_checkpoint=(partial(_require_resident_host_checkpoint, profile, expected=expected_checkpoint)
                                   if resume_existing else None),
        max_read_bytes=CHECKPOINT_MAX_BYTES if resident_engine is not None else None,
    ) as store:
        campaign = store.status()
        old_world = campaign["world"]
        if old_world.get(DELETED) is True:
            raise ValueError("Restore this co-op campaign in Manage Saves before hosting it")
        if start_zone and old_world.get("map") not in (None, start_zone):
            raise ValueError("An existing campaign resumes in its saved zone")
        if start_preset and old_world.get("map"):
            raise ValueError("An existing campaign already has a saved start and world seed")
        if stock_creator and old_world:
            raise ValueError("Load an existing campaign from the Host menu")
        entry_map = old_world.get("map", OBSERVATORY if start_preset or stock_creator else start_zone or MAP)
        authored = entry_map in AUTHORED_MAPS or expanded_zones and entry_map in EXPANDED_MAPS
        dynamic_entry = (not authored and entry_map not in PLAYTEST_MAPS and expanded_zones
                         and native_map_preflight.valid_campaign_package(entry_map))
        authored = authored or dynamic_entry
        if authored and not (native_zones and qualified_authored_routes(work)):
            raise ValueError("Authored co-op routes require the qualified C++ stage and --native-zones")
        if not authored and entry_map not in PLAYTEST_MAPS:
            raise ValueError("The campaign is saved in an unqualified zone")
        storage = native_host_save.checkpoint_profile(profile, campaign)
        if embedded_port is not None and not old_world:
            storage = native_host_save.SaveScope(profile, uuid.UUID(campaign["campaign_id"]).hex)
        save_scope = storage if isinstance(storage, native_host_save.SaveScope) else None
        if resident_engine is not None and save_scope is None:
            raise ValueError("The resident title requires a scoped campaign")
        if resident_native:
            persist_guest, native_profile = True, save_scope
        else:
            persist_guest, native_profile = _host_save_options(work, storage, native_guest, authored)
        if save_scope and (native_profile is None or not resident_native and not staged_script(work, "native_save_scope.lua")):
            raise ValueError("Restage the co-op save scope bridge to open this campaign")
        if extraction is not None and (old_world.get("map") or not authored or not native_guest or not native_profile
                                       or not staged_script(work, "main.lua", "native-extraction-prepare")):
            raise ValueError("Stock extraction settings require a new authored native campaign with detached guest saves")
        native_record = old_world.get("native_host_save")
        if resident_native and (save_scope is None or not (stock_creator or native_record)):
            raise ValueError("The native Host worker needs a scoped stock campaign")
        if native_record and native_profile is None:
            raise ValueError("Restage the current mod to restore this campaign's native host save")
        saved_party = party.load_party(old_world.get("party"))
        saved_dig_escrow = native_host_dig_live.escrow_frames(saved_party)
        host_dig_live = (not fixtures or host_dig_live_fixture or bool(saved_dig_escrow)) and _host_dig_available(
            work, authored, persist_guest, native_profile,
        )
        if (saved_dig_escrow or host_dig_live_fixture) and not host_dig_live:
            raise ValueError("Restage the live dig bridge to recover the committed stock sealed package")
        pending = pending_cube(saved_party)
        dream = native_dream.visit(saved_party)
        matrix = native_matrix.pending(saved_party)
        if resident_native and pending and pending[0] not in resident_transport.SUPPORTED:
            raise ValueError("The native Host worker cannot yet resume a pending scripted transfer")
        matrix_supported = authored and (resident_native or staged_script(work, "native_matrix.lua")
                                         and staged_script(work, "native_matrix_eather.lua"))
        if matrix and (pending or dream or not matrix_supported or not native_profile or not native_record
                       or entry_map != matrix["source"]):
            raise ValueError("The committed Matrix trip does not match its paired stock host save")
        if pending and (not authored or entry_map != pending[1]["source"]):
            raise ValueError("The campaign's committed item travel does not match its saved zone")
        if ((dream or entry_map in native_dream.PROFILES) and (
            pending or not dream or not authored
            or entry_map != (dream["source"] if dream["phase"] == "departing" else dream["destination"])
        )):
            raise ValueError("The campaign's Stardust visit does not match its saved zone")
        if dream and (not native_profile or not native_record):
            raise ValueError("The campaign's Stardust visit is missing its paired stock host save")
        process = transport = embedded = None
        controller = None
        result = "stopped"
        stop_reason = None
        cleanup_failed = False
        try:
            control.status(active=True, role="host", state="starting")
            identity = (direct_ip.resident_host_identity(work, directory)
                        if resident_engine is not None and direct_password is not None else _identity(directory / "save"))
            internal_port = embedded_port if embedded_port is not None else spare_udp_port()
            game_options = dict(native_events=native_events, native_guest=native_guest, native_zones=native_zones,
                                native_zone_walls=native_zone_walls, native_fixtures=fixtures, expanded_zones=expanded_zones,
                                native_shop_view=native_shop_view, guest_regen=guest_regen, guest_sickness=guest_sickness,
                                guest_mre=guest_mre, guest_held_fire=guest_held_fire,
                                native_dead_bridge_enemy_loot=native_dead_bridge_enemy_loot, guest_melee_canary=guest_melee_canary,
                                host_dig_live=host_dig_live, host_dig_live_fixture=host_dig_live_fixture, **stage_options)
            if embedded_port is not None:
                embedded = resident_engine or await _acquire_embedded_game(
                    work, directory, "host", headless, embedded_port, game_options)
                process, bridge = embedded, embedded.bridge
                embedded.attach_local_bridge()
            else:
                bridge_directory = directory / "run" / "game-bridge" / uuid.uuid4().hex
                process = launch(work, profile, bridge_directory, headless, internal_port,
                                 runtime_listener=runtime_listener, **game_options)
                bridge = Bridge(bridge_directory, process)
            ready = await bridge.wait_for(lambda state: state["state"] == "ready")
            if (dynamic_entry and not resident_native
                    and await native_map_preflight.wait_for_package(bridge, entry_map) is not True):
                raise ValueError(f"The save's map package is unavailable: {entry_map}")
            if save_scope:
                if embedded is None:
                    await select_save_scope(bridge, save_scope)
                else:
                    await embedded.select_save_scope(save_scope)
            if not resident_native and host_dig_live and not ready.get("native_host_dig_live_capability"):
                raise RuntimeError("The staged native add-on is missing its live dig bridge")
            if not resident_native and native_dead_bridge_enemy_loot and ready.get("native_enemy_loot_cqc_version") != 3:
                raise RuntimeError("The staged addon did not expose the exact placed CQC enemy loot bridge")
            extraction_rules = {}
            prepared_preset = None
            if start_preset:
                working_slot = "SFCoopLive_" + uuid.uuid4().hex
                world_seed = world_seed if world_seed is not None else 1 + secrets.randbelow(999_999)
                selected_rules = (difficulty,) if difficulty else ()
                snapshot = await bridge.command("native-fresh-campaign-prepare", start_preset, working_slot, str(world_seed),
                                                *selected_rules, timeout=8)
                prepared_preset = snapshot.get("native_fresh_campaign", {})
                if (prepared_preset.get("state") != "prepared" or prepared_preset.get("preset") != start_preset
                        or prepared_preset.get("map") != entry_map or prepared_preset.get("working_slot") != working_slot
                        or prepared_preset.get("difficulty") != (difficulty or "Mercy")
                        or prepared_preset.get("instance_seed") != world_seed):
                    raise RuntimeError("The staged title menu did not verify the exact stock preset and seed")
            if extraction is not None:
                keep, drops, shrink = extraction
                await bridge.command("native-extraction-prepare", str(keep), str(int(drops)), str(int(shrink)))
                extraction_rules = {"extraction_mode": 1, "items_kept_on_death": keep,
                                    "drop_bone_pile": int(drops), "lose_slot_per_death": int(shrink)}
            seed = world_seed if prepared_preset else checkpoint_seed(old_world) if staged_script(work, "world_seed.lua") else None
            arguments = (str(seed),) if seed is not None else ()
            if native_record:
                arguments = ("native-save", native_record["slot"])
                if "eather_remainder" in native_record:
                    arguments += (f"eather={native_record['eather_remainder']:.17g}",)
                if dream and (dream["phase"] != "departing" or entry_map in native_dream.PROFILES):
                    arguments += (dream["kind"],)
            if runtime_listener or embedded_port is not None:
                arguments += (f"listener={internal_port}",)
            if stock_creator:
                if resident_native:
                    initial_game = await embedded.create_stock_host(
                        save_scope,
                        on_progress=lambda game: control.status(
                            active=True, role="host", state="character_creation", game=game),
                    )
                else:
                    initial_game = await _stock_creator_launch(bridge, control, internal_port, save_scope)
                if initial_game is None:
                    stop_reason = "creator_cancelled"
                    return
                entry_map = initial_game["map"]
                if entry_map not in AUTHORED_MAPS and not (expanded_zones and entry_map in EXPANDED_MAPS):
                    raise RuntimeError("The stock creator selected an unqualified co-op start")
            elif resident_native:
                initial_game = await embedded.resume_stock_host(save_scope, native_record)
            else:
                await bridge.command("host", entry_map, *arguments)
                initial_game = await bridge.wait_for(lambda state: state["state"] == "hosting")
            if resident_native:
                await bridge.command("native-resident-host-friendly-fire", save_scope.id, "1" if friendly_fire else "0")
            elif configure_friendly_fire:
                await bridge.command("native-friendly-fire-rule", "1" if friendly_fire else "0")
            if extraction_rules:
                initial_game = await bridge.wait_for(
                    lambda game: all(game.get("native_rules", {}).get(key) == value
                                     for key, value in extraction_rules.items()), timeout=7,
                )
            if prepared_preset:
                initial_game = await bridge.wait_for(lambda game: game.get("native_fresh_campaign", {}).get("state")
                                                     in ("verified", "changed"), timeout=8)
                observed = initial_game["native_fresh_campaign"]
                if (observed != dict(prepared_preset, state="verified", proof="authoritative_pawn_adopted_stock_save")
                        or (native_host_save.directory(storage) / f"{working_slot}.sav").exists()):
                    raise RuntimeError(f"The native start preset failed stock adoption ({observed.get('proof', 'unknown')})")
            await asyncio.to_thread(verify_loopback_socket, process.pid, internal_port)
            if native_record:
                initial_game = await bridge.wait_for(
                    lambda game: game.get("native_host_save", {}).get("state") in {"restored", "changed"}, timeout=7,
                )
                receipt = initial_game["native_host_save"]
                if (receipt["state"] != "restored" or receipt["slot"] != native_record["slot"]
                        or initial_game.get("map") != entry_map or receipt["map"] != entry_map
                        or receipt["pawn"] != initial_game.get("pawns", {}).get("local", {}).get("name")
                        or receipt.get("eather_remainder") != native_record.get("eather_remainder")):
                    raise RuntimeError("The host pawn did not adopt the exact saved stock generation")
                control.event("native_host_save_restored", **receipt)
            if not resident_native and (seed is not None or native_record):
                initial_game = await bridge.wait_for(
                    lambda game: game.get("native_seed", {}).get("state") in {"verified", "save_only", "changed", "unavailable"},
                    timeout=7,
                )
                control.event("native_seed_restored", **initial_game["native_seed"])
            if resident_engine is not None and not resident_native:
                # Pending stock travel may run before the title sees a live host frame.
                resident_engine.record_initial_host_world(entry_map, initial_game)
            saved = old_world.get("host", {})
            if not resident_native and saved.get("map") == entry_map:
                try:
                    await bridge.restore("local", saved)
                except (RuntimeError, TimeoutError):
                    control.event("host_restore_partial")
                    with contextlib.suppress(RuntimeError, TimeoutError):
                        await bridge.restore("local", dict(saved, health=None))
            constructor, multi_options = Host, {}
            if max_guests > 1:
                from .multi_host import MultiHost
                constructor, multi_options = MultiHost, {"max_guests": max_guests}
            controller = constructor(store, control, game_build, identity, bind, port, fixtures, death_rules,
                              native_backend=native_backend, native_events=native_events, native_guest=native_guest,
                              native_zones=native_zones, authored_zones=authored, native_zone_walls=native_zone_walls,
                              native_profile=native_profile,
                              verify_native_roster=resident_native or staged_script(work, "native_roster.lua"),
                              persist_native_guest=persist_guest, matrix_supported=matrix_supported,
                              world_flush_supported=bool(authored and native_profile and not resident_native
                                                         and staged_script(work, "native_world_flush.lua")),
                              expanded_zones=expanded_zones,
                              native_shop_view=native_shop_view, native_loot_input=native_loot_input,
                              guest_regen=guest_regen, guest_sickness=guest_sickness, guest_mre=guest_mre,
                              broker_input=broker_input, wipe_view_enabled=wipe_view_enabled,
                              wire_board_enabled=wire_board_enabled, host_camera_input=host_camera_input,
                              dialogue_enabled=dialogue_enabled, mosby_dialogue_enabled=mosby_dialogue_enabled,
                              shopkeep_dialogue_enabled=shopkeep_dialogue_enabled, mama_dialogue_enabled=mama_dialogue_enabled,
                              sewer_dialogue_enabled=sewer_dialogue_enabled,
                              mosby_station_enabled=mosby_station_enabled,
                              mindcore_view_enabled=mindcore_view_enabled,
                              native_guest_controls=native_guest_controls, guest_held_fire=guest_held_fire,
                              native_dead_bridge_enemy_loot=native_dead_bridge_enemy_loot, host_dig_live=host_dig_live,
                              host_dig_live_fixture=host_dig_live_fixture,
                              exact_guest_binding=resident_native or (
                                  persist_guest and staged_script(work, "guest_save.lua", "native-guest-bind-exact")),
                              **multi_options)
            controller.internal_port = internal_port
            if dynamic_entry:
                controller.allowed_maps |= {entry_map}
            if controller.smg_holds:
                controller.smg_holds.bridge = bridge
            controller.last_game = bridge.snapshot() or initial_game
            controller.last_seen = time.monotonic()
            if extraction_rules:
                revision = await controller.checkpoint_native(bridge)
                control.event("native_extraction_configured", revision=revision, rules=extraction_rules)
            if prepared_preset:
                revision = await controller.checkpoint_native(bridge)
                control.event("native_start_preset_committed", revision=revision,
                              preset=start_preset, seed=world_seed)
            if stock_creator:
                revision = await controller.checkpoint_native(bridge)
                control.event("native_stock_creator_committed", revision=revision, map=entry_map)
            rest = old_world.get("native_rest")
            if not resident_native and authored and isinstance(rest, dict):
                qualified_rest = native_blue.saved_rest(rest.get("destination"), rest.get("bed"))
                if not qualified_rest:
                    raise ValueError("The campaign's saved native rest point is invalid")
                restored, route = await controller.blue_route(bridge, "native-blue-rest-restore",
                                                              qualified_rest["destination"], qualified_rest["bed"])
                if route["destination"] != qualified_rest["destination"] or route["bed"] != qualified_rest["bed"]:
                    raise RuntimeError("The saved native rest point did not restore")
                controller.last_game = restored
                controller.last_seen = time.monotonic()
            if pending and not resident_native:
                methods = {"gold": controller.resume_gold, "blue": controller.resume_blue}
                resume = methods.get(pending[0]) or partial(controller.resume_random_cube, cube=pending[0])
                await resume(bridge, None, recovery=True)
            if not resident_native and dream and dream["phase"] == "departing":
                await controller.depart_dream(bridge, None, recovery=True)
            elif not resident_native and dream:
                controller.last_game = await bridge.wait_for(
                    partial(controller.dream_isolated, destination=dream["destination"]), timeout=7)
                controller.last_seen = time.monotonic()
                await controller.ensure_dream_stack(bridge, dream)
                await controller.advance_dream(bridge, None)
            elif matrix and not resident_native:
                await matrix_service.resume(controller, bridge, None, recovery=True)
            if (not resident_native and host_dig_live and controller.last_game.get("map") == CROSSROADS
                    and native_host_dig_live.escrow_frames(controller.party)):
                if not _set_host_dig_heartbeat(bridge, int(time.time())):
                    raise RuntimeError("The local stock dig lease could not start for escrow recovery")
                controller.last_game = await bridge.wait_for(
                    lambda game: game.get(native_host_dig_live.KEY, {}).get("state") == "ready", timeout=5)
                controller.last_seen = time.monotonic()
                await native_host_dig_live.settle(controller, bridge)
            enrollment = (None if direct_password is None else direct_ip.Enrollment(
                store, identity, game_build, PROTOCOL, controller.guest_features(), direct_password,
                steam_profile=steam_session.transport.peer_profile if steam_session else None))

            transport = await link.start_host(bind, port, "127.0.0.1", internal_port, identity,
                                              partial(controller.admit_link, direct_enrollment=enrollment),
                                              on_disconnect=controller.disconnected,
                                              on_request=controller.guest_request, max_game_guests=max_guests,
                                              **({"enroll": enrollment} if enrollment is not None else {}))
            controller.port = transport.address[1]
            control.event("listening", address=bind, port=controller.port)
            async with contextlib.AsyncExitStack() as scope:
                pause_exit = (native_session_exit.PauseExit(bridge, control, "host", engine=process)
                              if embedded and controller.native_zones and bridge.local_bridge is not None
                              and bridge.local_bridge.has_pause_exit else None)
                if steam_session is not None:
                    native_invite = (bridge.local_bridge if resident_native and pause_exit is not None
                                     and bridge.local_bridge.has_pause_steam_invite else None)
                    await scope.enter_async_context(steam_session.host_panel(
                        bridge.directory, bind, controller.port, identity.certificate_pem, control, access=steam_access,
                        pause_token=pause_exit.active_token if pause_exit is not None else lambda: None,
                        native_invite=native_invite))
                await controller.run(bridge, transport, pause_exit=pause_exit)
        except (Exception, asyncio.CancelledError) as error:
            result = "stopped" if isinstance(error, asyncio.CancelledError) else "failed"
            stop_reason = "host_cancelled" if result == "stopped" else native_session_exit.HOST_SESSION_FAILED
            reason = controller.session_stop_reason if controller else None
            report_fault(control, "host_stopping", error, outcome=result, reason=reason or stop_reason)
            raise
        finally:
            try:
                try:
                    if controller:
                        controller.stopping = True
                        controller.refuse_pending_native_requests()
                        reason = controller.session_stop_reason
                        if (transport is not None and reason != "host_session_ended"
                                and (result == "failed" or controller.native_checkpoint_unsafe)
                                and (revision := store.status()["revision"]) > 0):
                            with contextlib.suppress(OSError, RuntimeError):
                                peers = await transport.announce_session_end(control.generation, revision, recovery=True)
                                control.event("host_recovery_notified", revision=revision, peers_acknowledged=peers)
                        if native_guest and not resident_native and process.poll() is None:
                            with contextlib.suppress(OSError, RuntimeError):
                                await bridge.command("native-guest-clear", timeout=2)
                finally:
                    await _stop_session_game(transport, process, embedded)
            except (Exception, asyncio.CancelledError) as error:
                result = "failed"
                cleanup_failed = True
                report_fault(control, "host_cleanup_failed", error, reason="host_cleanup_failed")
                raise
            finally:
                reason = controller.session_stop_reason if controller else None
                if not reason and controller and controller.native_checkpoint_unsafe:
                    reason = native_session_exit.HOST_CHECKPOINT_UNSAFE
                control.status(active=False, role="host", state=result, campaign=store.status(),
                               stop_reason=reason or stop_reason, cleanup_failed=cleanup_failed)


async def probe_transport(bridge: Bridge, item: str) -> dict:
    if item not in TRANSPORT_FIXTURES:
        raise ValueError("Choose " + ", ".join(TRANSPORT_FIXTURES))
    snapshot = await bridge.command("native-transport-probe", item, timeout=6)
    return {"native_transport": snapshot.get("native_transport")}


def load_invite(file: Path, build: str) -> dict:
    return validate_invite(read_json(file, limit=32_768), build)


def validate_invite(invite: dict, build: str, *, catalog: bool = False) -> dict:
    required = {"schema", "host", "port", "certificate", "guest_id", "credential",
                "game_build", "protocol_version"}
    if not catalog:
        required.add("character_id")
    if type(invite) is not dict or not required.issubset(invite) or invite["schema"] != 1:
        raise ValueError("Unrecognized invitation file")
    if invite["game_build"] != build or invite["protocol_version"] not in {1, 2, PROTOCOL}:
        raise ValueError("Invitation and staged game/mod build are incompatible")
    if not isinstance(invite["host"], str) or type(invite["port"]) is not int or not 0 < invite["port"] < 65536:
        raise ValueError("Invitation has an invalid endpoint")
    if not all(isinstance(invite[key], str) for key in required - {"schema", "port", "protocol_version"}):
        raise ValueError("Invitation has invalid credential fields")
    if any(type(invite[key]) is not bool for key in
           ("native_zones", "native_zone_walls", "native_guest_controls", "native_guest_held_fire", "expanded_zones", "native_shop_view", "native_loot_input",
            "native_broker_input", "native_wipe_view", "native_wire_board", "native_dialogue", "native_dialogue_mosby",
            "native_mosby_station", "native_mindcore_view", "native_dialogue_shopkeep", "native_dialogue_mama", "native_dialogue_sewer",
            "native_guest_mre")
           if key in invite):
        raise ValueError("Invitation has invalid native travel settings")
    if invite.get("native_guest_controls") and not invite.get("native_zones"):
        raise ValueError("Invitation enables stock guest controls without native zones")
    if invite.get("native_guest_held_fire") and not invite.get("native_guest_controls"):
        raise ValueError("Invitation enables held fire without stock guest controls")
    if invite.get("native_dialogue_shopkeep") and not invite.get("native_dialogue"):
        raise ValueError("Invitation enables the ShopKeep conversation without stock dialogue")
    if invite.get("native_dialogue_mama") and not invite.get("native_dialogue"):
        raise ValueError("Invitation enables Mama's conversation without stock dialogue")
    if invite.get("native_dialogue_sewer") and not invite.get("native_dialogue"):
        raise ValueError("Invitation enables the Sewer Thing's conversation without stock dialogue")
    if invite.get("native_guest_mre") and not invite.get("native_zones"):
        raise ValueError("Invitation enables stock guest MRE use without native zones")
    return invite


async def open_admission(transport, invite: dict, request: dict, *, timeout: float,
                         queue: bool = False, on_wait=None) -> dict:
    """Retry only bounded, authenticated waiting states reported by the host."""
    windows = {"guest_already_connected": 2.0, "native_roster_unavailable": 5.0}
    # A guest can reopen the creator while its previous catalogue link is
    # timing out. That retry is independent of the gameplay link.
    catalogue = request.get("catalog") is True
    if catalogue:
        windows["guest_already_connected"] = link.PEER_IDLE_TIMEOUT + 2.0
    if queue or catalogue:
        windows[CHECKPOINT_PENDING] = CHECKPOINT_WAIT
    if queue:
        windows.update(guest_already_connected=14.0, travel_in_progress=25.0, wipe_in_progress=35.0,
                       native_runtime_retiring=NATIVE_RUNTIME_RETIREMENT_WAIT)
        if not catalogue:
            windows[ENROLLMENT_PENDING] = ENROLLMENT_WAIT
    retry_interval = .5 if catalogue else .25
    started = time.monotonic()
    retirement_seen = False
    after_retirement = None
    phase_starts = {}
    while True:
        result = await transport.connect(
            invite["host"], invite["port"], invite["certificate"], request, timeout=timeout,
        )
        if result.get("accepted"):
            return result
        reason = result.get("reason")
        if not isinstance(reason, str) or reason not in windows:
            return result
        now = time.monotonic()
        if reason == NATIVE_RUNTIME_RETIRING:
            retirement_seen = True
        elif retirement_seen and after_retirement is None:
            after_retirement = now
        window_start = after_retirement if after_retirement is not None and reason != NATIVE_RUNTIME_RETIRING else started
        if queue and reason in ("travel_in_progress", CHECKPOINT_PENDING, ENROLLMENT_PENDING):
            # Travel can finish just as the destination starts saving or assigning
            # slots. Allow each observed phase once, even if the host cycles back.
            phase_start = phase_starts.setdefault(reason, now if phase_starts else window_start)
            window_start = max(window_start, phase_start)
        if (now - window_start >= windows[reason]
                or retirement_seen and now - started >= NATIVE_RUNTIME_RETIREMENT_WAIT):
            return result
        if on_wait:
            on_wait(reason)
        await asyncio.sleep(1.0 if reason == NATIVE_RUNTIME_RETIRING else retry_interval)


async def character_catalog(work: Path, invitation: Path, name: str | None,
                            operation_id: str | None, *, appearance: str | None = None,
                            profile: str | None = None) -> dict:
    invite = load_invite(invitation, staged_build(work))
    return await _character_catalog(invite, name, operation_id, appearance=appearance, profile=profile)


async def direct_catalog(work: Path, profile: Path, host: str, port: int, password: str,
                         name: str | None, operation_id: str | None) -> dict:
    build = staged_build(work)
    connection = await direct_ip.connect(profile, host, port, password, build, PROTOCOL)
    invite = validate_invite(connection.session(), build, catalog=True)
    return await _character_catalog(invite, name, operation_id)


async def _character_catalog(invite: dict, name: str | None, operation_id: str | None, *,
                             appearance: str | None = None, profile: str | None = None) -> dict:
    admission = {key: invite[key] for key in ("guest_id", "credential", "character_id", "game_build") if key in invite}
    admission.update({"protocol_version": PROTOCOL, "catalog": True})
    client = await link.start_client(catalog_only=True)
    try:
        result = await open_admission(client, invite, admission, timeout=6)
        if not result.get("accepted") or result.get("game_access") is not False:
            refusal = {"ok": False, "error": "The host declined character catalog access"}
            reason = result.get("reason")
            if reason == "guest_already_connected":
                refusal.update(reason="guest_already_connected", error="The host still sees your previous connection.")
            elif reason in ("host_unavailable", "catalog_capacity", CHECKPOINT_PENDING):
                refusal["reason"] = reason
            return refusal
        if name is None:
            return await client.request({"action": "characters"})
        request = {"action": "create-character", "name": name, "operation_id": operation_id or uuid.uuid4().hex}
        if appearance is not None:
            request["appearance"] = appearance
        if profile is not None:
            request["profile"] = profile
        # Creation can wait for a normal campaign checkpoint before it writes.
        # Give the catalogue link time for the host's result to make the trip back.
        return await client.request(request, timeout=link.CHARACTER_CREATION_TIMEOUT + 2.0)
    finally:
        await client.close()


class Client:
    departure_offer: tuple[str, str] | None = None
    departure_ready: tuple[str, str] | None = None
    stock_join_generation = 0

    map_package_check: tuple[tuple[str, str, str], str, str, asyncio.Task] | None = None

    def __init__(self, control: Control, transport, invite: dict, bridge: Bridge, auto_delay: float = 1, *,
                 allowed_maps: frozenset[str] = PLAYTEST_MAPS, guest_primary_input: bool = False, guest_clock: bool = False,
                 dynamic_maps: bool = False, host_route_closed: Callable[[], bool] | None = None):
        self.control = control
        self.transport = transport
        self.invite = invite
        self.bridge = bridge
        self.allowed_maps = allowed_maps
        self.dynamic_maps = dynamic_maps
        self.endpoint = f"127.0.0.1:{transport.address[1]}"
        self.auto_delay = auto_delay
        self.next_retry = 0.0
        self.host_link_lost_at: float | None = None
        self.host_route_closed = host_route_closed
        self.suspended = False
        self.host_session = None
        self.needs_travel = False
        self.loading_zone: str | None = None
        self.zone_fade_from: str | None = None
        self.source_fade: tuple[tuple[str, str, str], str, float] | None = None
        self.last_game = {}
        self.gameplay = {}
        self.gameplay_snapshots = gameplay_snapshot.ClientSnapshots()
        self.resident_party = native_resident_party.GuestRecovery()
        self.resident_wipe = native_resident_wipe.GuestWipe()
        self.resident_bags = native_resident_bags.GuestBags()
        self.zone_epoch = None
        self.viewer_role = "guest"
        self.expected_zone = None
        self.loot_tracking = None
        self.loose_pickup_view = native_loose_pickup.PickupView()
        self.resident_placed_pickup_view = native_resident_placed_pickup.GuestView()
        self.resident_drop_motion = resident_drops.DropMotionView()
        self.quest_placement_view = native_loose_pickup.QuestPlacementView()
        self.pickup_playback = native_pickup_audio.Playback()
        self.voice_playback = native_voice.Playback()
        self.resident_audio = resident_audio.Playback(self.pickup_playback, self.voice_playback)
        self.resident_avatar_view = resident_avatar.View()
        self.hurt_playback = native_damage_feedback.Playback()
        self.weather_sirens = native_weather_view.SirenPlayback()
        self.weather_lightning = native_weather_view.LightningPlayback()
        self.storm_ambience = native_storm_ambience.Projection()
        self.world_view_cursor = None
        self.resident_world_view_job = None
        self.world_view_projected_at = 0.0
        self.anomaly_playback = native_anomaly_effects.Playback()
        self.acid_pool_playback = native_anomaly_effects.AcidPoolPlayback()
        self.exit_wall_view = native_exit_walls.Playback()
        self.fixed_explosive_playback = native_anomaly_effects.FixedExplosivePlayback()
        self.drum_fire_playback = native_drum_fire.ResidentPlayback()
        self.mobile_canister_playback = native_anomaly_effects.MobileCanisterPlayback()
        self.stock_explosion_playback = native_anomaly_effects.ResidentStockExplosionPlayback()
        self.electrode_playback = native_anomaly_effects.ElectrodePlayback()
        self.jammer_playback = native_flood_jammer.JammerPlayback()
        self.angler_playback = native_anomaly_effects.AnglerPlayback()
        self.destructible_playback = native_destructibles.Playback()
        self.weapon_shot_playback = native_weapon_fire_view.Playback()
        self.loot_motion_playback = native_stock_enemy_drops.MotionPlayback()
        self.snapshot_request: asyncio.Task[tuple[dict, float]] | None = None
        self.gameplay_change_wakeup: asyncio.TimerHandle | None = None
        self.travel_report_attempts: dict[str, tuple[tuple, float]] = {}
        self.next_snapshot = 0.0
        self.last_snapshot_started = float("-inf")
        self.avatar_motion_coverage = resident_avatar_motion.SnapshotCoverage()
        self.last_sprint_sent = None
        self.last_aim_sent = None
        self.last_voice_attempt = self.last_voice_ack = None
        self.last_avatar_sent = None
        self.next_avatar_attempt = 0.
        self.last_utility_edges: dict[str, tuple] = {}
        self.utility_clear_deadlines: dict[str, tuple[str, float]] = {}
        self.next_projection = 0.0
        self.gameplay_seen = 0.0
        self.guest_clock = native_guest_clock.GuestClockView() if guest_clock else None
        self.downed_markers = native_downed_markers.MarkerView()
        self.enemy_shell_view = native_enemy_shells.ShellView()
        self.shop_view = native_shop_view.ShopView() if invite.get("native_shop_view") else None
        self.npc_barter_view = native_npc_barter.View() if self.shop_view else None
        self.resident_barter_view = native_resident_barter_guest.GuestBarter() if self.shop_view else None
        self.trade_presence = native_trade_screen.GuestPresence() if self.shop_view else None
        self.sewer_view = native_resident_sewer.GuestSewer()
        self.server_transitioning = False
        self.native_return_reservation: int | None = None
        self.native_return_retry_allowed = False
        self.empty_zone_retry = native_zone_rejoin.EmptyZoneRetry()
        self.initial_entry_retry = native_zone_rejoin.InitialEntryRetry()
        self.game_visit: tuple[str, str, str] | None = None
        self.pending_game_join: tuple[tuple[str, str, str], int, str | None] | None = None
        self.last_reload_intent = 0
        self.tube_reload = None
        self.native_reload_projection_sequence = 0
        self.last_equipment_selection = None
        self.equipment_selection_retry = None, 0.0
        self.last_flare_intent = 0
        self.cooked_meals = native_guest_consumable.GuestCookedMeals()
        self.guest_primary_input = guest_primary_input
        self.guest_held_input = native_smg_hold.GuestInput(self) if invite.get("native_guest_held_fire") else None
        self.melee_input = native_guest_melee.GuestInput(self) if guest_primary_input else None
        self.mindcore_carry = native_mindcore_carry.GuestInput(self) if invite.get("native_zones") else None
        self.resident_tape = native_resident_tape.GuestTape(self)
        self.resident_scientist = native_resident_scientist.GuestScientist(self)
        self.board_inventory = native_board_contract.GuestInventoryReceipts(self)
        self.resident_package_delivery = native_package_handoff_journal.GuestDelivery()
        self.prop_carry = native_prop_carry.Guest(self)
        self.last_primary_intent = 0
        self.last_stock_inventory_action = 0
        self.stock_inventory_job = None
        self.guest_ui = native_guest_ui.GuestView()
        self.guest_inventory_bootstrap = native_guest_inventory.GuestBootstrap()
        self.guest_personal_actions = native_inventory_layout.GuestPersonalActions()
        self.projectile_prop_acks = native_resident_combat.GuestProjectilePropAcks()
        self.guest_wallet = native_wallet.GuestWallet()
        self.guest_quest_rewards = native_rewards.GuestRewards()
        self.guest_reputation = native_stock_reputation.GuestReputation()
        self.guest_grants = native_inventory_grant.GuestGrants()
        self.crate_intents = native_loot.OpenIntents()
        self.crate_lids = native_loot.GuestCrateProjection()
        self.crate_roll_view = native_loot.GuestRollView()
        self.provisional_crate_rolls = {}
        directory = getattr(bridge, "directory", None)
        self.trace_crate_timing = (isinstance(directory, Path) and bridge.local_bridge is not None and
                                   (directory / native_world_loot.CRATE_TIMING_FIXTURE).is_file())
        self.world_loot_wake = asyncio.Event()
        self.last_lockpick_result = 0
        self.pending_lockpick_unlocks: dict[int, str] = {}
        self.stock_door_requests = {}
        self.stock_pickup_requests = {}
        self.stock_drop_sources = {}
        self.deferred_stock_pickups = deque(), deque()
        self.stock_door_view = native_stock_door.GuestView()
        self.crate_unlock_view = native_loot.CrateUnlockView()
        self.next_resident_door_projection = 0.0
        self.next_resident_switch_projection = 0.0
        self.next_resident_weather_projection = 0.0
        self.stock_switch_view = native_stock_switch.GuestView()
        self.stock_pickup_slots = asyncio.Semaphore(_LOCAL_STOCK_PICKUP_REQUESTS)
        self.last_broker_intent = 0
        self.wire_board = native_wire_board.WireBoardView(bridge, control) if invite.get("native_wire_board") else None
        self.stock_quest_journal = native_stock_quest_journal.GuestView()
        self.dead_drop_projection = (None, 0.0)
        self.dialogue_view = (native_dialogue.DialogueView(
            bridge, control, mosby=invite.get("native_dialogue_mosby", False),
            shopkeep=invite.get("native_dialogue_shopkeep", False), shopkeep_view=invite.get("native_shop_view", False),
            mama=invite.get("native_dialogue_mama", False),
            sewer=invite.get("native_dialogue_sewer", False),
        )
                              if invite.get("native_dialogue") else None)
        self.mosby_station = native_mosby_station_view.StationView(bridge, control) if invite.get("native_mosby_station") else None
        self.mindcore_view = (native_mindcore_view.MindCoreView(bridge, control, invite["character_id"])
                              if invite.get("native_mindcore_view") else None)
        self.wipe_view = native_wipe_view.WipeView(bridge, control, invite["character_id"]) if invite.get("native_wipe_view") else None
        self.world_loot = native_world_loot.Projection()
        self.primary_scope = None
        self.primary_request = None
        self.next_primary_renewal = 0.0
        self.primary_magazine = None
        self.primary_magazine_attempt = None
        self.bag_projection_key = None
        self.stack_drop_projection = native_guest_drop_projection.Projection()
        self.stopping = False
        self.session_stop_reason: str | None = None

    async def connect(self, timeout: float = 6, *, queue: bool = False) -> dict:
        await self.cancel_stock_inventory()
        await self.cancel_gameplay_snapshot()
        self.gameplay_snapshots.clear()
        self.update_map_package_check(None)
        request = {key: self.invite[key] for key in ("guest_id", "credential", "character_id", "game_build")}
        request["protocol_version"] = PROTOCOL
        if isinstance(self.transport.runtime_id, str):
            request["runtime_id"] = self.transport.runtime_id
        result = await open_admission(
            self.transport, self.invite, request, timeout=timeout, queue=queue,
            on_wait=self.admission_wait if queue else None,
        )
        if not result.get("accepted") or not self.transport.game_access:
            self.next_retry = time.monotonic() + 3
            raise JoinRefused(result.get("reason") if result.get("accepted") is False else None)
        if result.get("character_id") != request["character_id"]:
            await self.transport.disconnect()
            raise RuntimeError("Host admission did not confirm the selected character")
        session = result.get("session_id")
        if not isinstance(session, str) or len(session) != 32:
            await self.transport.disconnect()
            raise RuntimeError("Host did not return a valid session ID")
        if result.get("resumed") is not True:
            self.pending_game_join = None
        if self.host_session and self.host_session != session:
            await self.clear_zone_loading()
            self.zone_fade_from = None
            self.needs_travel = True
            self.gameplay = {}
            self.zone_epoch = None
            self.expected_zone = None
            self.loot_tracking = None
            self.gameplay_seen = 0.0
            self.server_transitioning = False
        destination = result.get("zone")
        if not isinstance(result.get("zone_epoch"), str) or not isinstance(destination, str):
            await self.transport.disconnect()
            raise RuntimeError("Host did not return a valid zone")
        if destination not in self.allowed_maps:
            installed = self.dynamic_maps and await native_map_preflight.wait_for_package(
                self.bridge, destination, source_current=lambda: self.transport.game_access)
            if installed is not True or not self.transport.game_access:
                if not self.transport.game_access:
                    reason = "host_unavailable"
                else:
                    reason = HOST_MAP_UNAVAILABLE if installed is False else HOST_MAP_UNCONFIRMED
                await self.transport.disconnect()
                package = destination if native_map_preflight.valid_campaign_package(destination) else None
                self.control.event("guest_map_preflight_refused", package=package, reason=reason)
                raise JoinRefused(reason)
            self.allowed_maps |= {destination}
        if self.zone_epoch and result["zone_epoch"] != self.zone_epoch:
            self.needs_travel = True
            self.empty_zone_retry.note_transition(session, result["zone_epoch"], result["zone"])
        elif result.get("resumed") is False and self.game_visit == (session, result["zone_epoch"], destination):
            # The new lease has no stock connection even if the old client frame still says connected.
            self.needs_travel = True
        self.zone_epoch = result["zone_epoch"]
        self.expected_zone = result["zone"]
        self.host_session = session
        self.host_link_lost_at = None
        self.native_return_reservation = None
        self.native_return_retry_allowed = False
        self.next_snapshot = 0.0
        self.last_snapshot_started = float("-inf")
        self.avatar_motion_coverage.clear()
        self.travel_report_attempts.clear()
        self.last_sprint_sent = self.last_aim_sent = None
        self.last_voice_attempt = self.last_voice_ack = None
        self.last_avatar_sent = None
        self.next_avatar_attempt = 0.
        self.last_utility_edges.clear()
        self.utility_clear_deadlines.clear()
        self.stack_drop_projection.rebind()
        self.crate_lids.reset()
        self.control.event("client_link_authenticated", character_id=request["character_id"],
                           resumed=bool(result.get("resumed")))
        return result

    def admission_wait(self, reason: str) -> None:
        self.control.status(active=True, role="client", state="waiting_for_host", wait_reason=reason,
                            character_id=self.invite["character_id"])

    async def guest_world_start(self, visit: tuple[str, str, str]) -> tuple[str, ...]:
        """Use the existing authenticated destination snapshot for a real embedded guest load."""
        session, epoch, area = visit
        if (not getattr(self.bridge, "local_bridge", None) or not self.transport.game_access
                or area in PLAYTEST_MAPS or area not in self.allowed_maps):
            return ()
        game = self.bridge.snapshot() or self.last_game
        scope = self.invite["character_id"].replace("-", "")
        if (game.get("state"), game.get("map"), game.get("save_scope")) != ("ready", MENU, scope):
            return ()
        try:
            reply = await self.transport.request(
                {"action": "snapshot", "zone_epoch": epoch, native_guest_clock.WORLD_START: True}, timeout=1,
            )
        except (OSError, RuntimeError, ValueError):
            return ()
        if (not self.transport.game_access or (self.host_session, self.zone_epoch, self.expected_zone) != visit
                or not isinstance(reply, dict) or reply.get("ok") is not True
                or reply.get("travel_in_progress") is not False or (reply.get("zone_epoch"), reply.get("zone")) != (epoch, area)):
            return ()
        start = reply.get(native_guest_clock.WORLD_START)
        static_key = native_guest_clock.STATIC_WORLD_SEED
        if (not isinstance(start, dict) or start.keys() - {static_key} != {"session", "epoch", "map", "seed", "milliseconds"}
                or (start["session"], start["epoch"], start["map"]) != (session, epoch, area)):
            return ()
        seed, milliseconds = start["seed"], start["milliseconds"]
        if (type(seed) is not int or not -2147483648 <= seed <= 2147483647
                or type(milliseconds) is not int or not 0 < milliseconds <= native_guest_clock.MAX_MILLISECONDS):
            return ()
        values = (str(seed), str(milliseconds))
        if static_key in start:
            static = start[static_key]
            if not native_guest_clock.valid_static_seed(static):
                return ()
            return (*values, "-" if static is None else str(static))
        return values

    async def open_game_link(self, *, timeout: float = native_zone_rejoin.JOIN_WAIT, renew_endpoint: bool = False) -> None:
        visit = self.host_session, self.zone_epoch, self.expected_zone
        if not native_zone_rejoin.may_join(self, visit):
            return
        arguments = ()
        if self.invite.get("native_zones"):
            if not native_mindcore_carry.token(self.host_session) or not native_mindcore_carry.token(self.zone_epoch):
                raise RuntimeError("The native client requires an authenticated host and zone")
            arguments = visit
        self.pending_game_join = None
        if renew_endpoint:
            await self.transport.renew_game_endpoint()
            self.endpoint = f"127.0.0.1:{self.transport.address[1]}"
        else:
            self.transport.reset_game_endpoint()
        self.needs_travel = True
        world_start = await self.guest_world_start(visit) if arguments else ()
        if not native_zone_rejoin.may_join(self, visit):
            return
        if not native_zone_rejoin.preserves_private_scope(self, self.bridge.snapshot()):
            raise RuntimeError("The private guest save scope changed before native rejoin")
        resident_join = arguments and getattr(self.bridge, "resident_guest_lifecycle", False)
        if resident_join:
            scope = self.invite["character_id"].replace("-", "")
            loopback_port = self.endpoint.removeprefix("127.0.0.1:")
            started = await native_zone_rejoin.command_with_ack(
                self.bridge, "native-resident-guest-join", scope, *arguments, loopback_port, *world_start,
                current=lambda: native_zone_rejoin.may_join(self, visit), control=self.control)
        else:
            started = await self.bridge.command("join", self.endpoint, *arguments, *world_start)
        if started is None or not native_zone_rejoin.may_join(self, visit):
            return
        sequence = started.get("sequence")
        if resident_join and type(sequence) is int:
            self.pending_game_join = visit, sequence, started.get("ack", {}).get("id")
            self.empty_zone_retry.note_stock_join(visit, sequence)
            if self.game_visit is None:
                # The title's stall timer follows confirmed startup progress,
                # including a replacement stock attempt after a slow load.
                self.control.status(active=True, role="client", state="starting",
                                    character_id=self.invite["character_id"], game=started)
        self.last_game = started
        try:
            await self.wait_game_link(timeout, visit=visit, after_sequence=sequence)
        except TimeoutError:
            state = self.last_game
            if (resident_join and native_zone_rejoin.may_join(self, visit)
                    and self._matches_pending_game_join(visit, state)
                    and (state.get("mode"), state.get("state")) == ("client", "joining")
                    and state.get("map") in (MENU, visit[2])
                    and self.transport.game_packets_sent > 0 and self.transport.game_packets_received > 0):
                # A travel reservation can request an early route retry. Give the
                # accepted stock connection time to arrive if its route is working.
                self.control.event("native_guest_join_waiting_for_arrival", map=visit[2], zone_epoch=visit[1])
                await self.wait_game_link(native_zone_rejoin.ACTIVE_JOIN_GRACE, visit=visit, after_sequence=sequence)
            elif not await self.empty_zone_retry.after_timeout(self, visit[1]):
                raise

    async def wait_game_link(self, timeout: float, *, visit=None, after_sequence=None) -> None:
        visit = visit or (self.host_session, self.zone_epoch, self.expected_zone)

        def joined(state):
            if self.pending_game_join is not None:
                return self._pending_game_connection(visit, state)
            return ((state["state"], state["map"]) == ("connected", visit[2])
                    and not state.get("native_guest_binding_pending")
                    and (after_sequence is None or state.get("sequence", -1) >= after_sequence)
                    and native_zone_rejoin.preserves_private_scope(self, state))

        def returned_to_title(state):
            return (state is not None and state.get("map") == MENU
                    and (state.get("mode"), state.get("state")) in {("idle", "ready"), ("client", "disconnected")}
                    and state.get("server_connection") is False and state.get("remote_clients") == 0
                    and self._matches_pending_game_join(visit, state))

        def note_title_return(state):
            self.last_game = state
            self.control.event("native_guest_join_returned_to_title", zone_epoch=visit[1], map=visit[2])
            if (self.game_visit is not None and self.native_return_reservation is not None
                    and self.native_return_retry_allowed):
                raise native_zone_rejoin.ReservedReturnToTitle("The reserved stock join returned to title")

        def current():
            return (native_zone_rejoin.may_join(self, visit)
                    and (self.host_route_closed is None or not self.check_host_unreachable()))

        def finished(state):
            if not current():
                return True
            if (state.get(NATIVE_RESIDENT_GUEST_STATUS) is True
                    and (after_sequence is None or state.get("sequence", -1) >= after_sequence)):
                self.initial_entry_retry.observe_entry(self, visit, state)
            return joined(state) or returned_to_title(state)

        async def follow_host():
            while current():
                await self.refresh_gameplay(project=False, wait=False)
                if not current():
                    return
                await asyncio.sleep(.15)

        tasks = ()
        try:
            if getattr(self.transport, "connected", False):
                # Loading can suspend native frames. An authenticated host change
                # must be able to end the wait even without another game sample.
                observation = asyncio.create_task(self.bridge.wait_for(finished, timeout=timeout))
                watcher = asyncio.create_task(follow_host())
                tasks = observation, watcher
                done, _ = await asyncio.wait(tasks, return_when=asyncio.FIRST_COMPLETED)
                if watcher in done:
                    watcher.result()
                    return
                observed = observation.result()
            else:
                observed = await self.bridge.wait_for(finished, timeout=timeout)
            if not current():
                return
            if joined(observed):
                self._complete_game_link(observed)
            elif returned_to_title(observed):
                note_title_return(observed)
        except TimeoutError:
            if not current():
                return
            snapshot = self.bridge.snapshot()
            if self.pending_game_join and self._finish_pending_game_join(visit, snapshot):
                return
            if returned_to_title(snapshot):
                note_title_return(snapshot)
                return
            self.last_game = snapshot or self.last_game
            self.control.event("native_game_join_timeout", retain_fault=True, zone_epoch=self.zone_epoch,
                               phase=self.last_game.get("state"), map=self.last_game.get("map"),
                               diagnostic=self.last_game.get("diagnostic"),
                               sent=self.transport.game_packets_sent, received=self.transport.game_packets_received,
                               local_datagrams=self.transport.game_local_datagrams)
            raise
        finally:
            for task in tasks:
                task.cancel()
            if tasks:
                await asyncio.gather(*tasks, return_exceptions=True)

    def _matches_pending_game_join(self, visit, snapshot: dict | None) -> bool:
        pending = self.pending_game_join
        return bool(pending and pending[0] == visit and snapshot
                    and snapshot.get(NATIVE_RESIDENT_GUEST_STATUS) is True
                    and snapshot.get("save_scope") == self.invite["character_id"].replace("-", "")
                    and type(snapshot.get("sequence")) is int and snapshot["sequence"] > pending[1]
                    and self.bridge.process.poll() is None)

    def _pending_game_connection(self, visit, snapshot: dict | None) -> bool:
        return (self._matches_pending_game_join(visit, snapshot)
                and (snapshot.get("mode"), snapshot.get("state"), snapshot.get("map")) == ("client", "connected", visit[2])
                and not snapshot.get("native_guest_binding_pending")
                and snapshot.get("server_connection") is True)

    def _finish_pending_game_join(self, visit, snapshot: dict | None) -> bool:
        # A newer native frame can settle an accepted join after the wait ended.
        if not self._pending_game_connection(visit, snapshot):
            return False
        self._complete_game_link(snapshot)
        self.control.event("native_guest_late_join_completed", zone_epoch=visit[1], map=visit[2])
        return True

    def _complete_game_link(self, connected: dict) -> None:
        self.pending_game_join = None
        self.last_game = connected
        self.world_view_cursor = None
        self.world_view_projected_at = 0.0
        self.needs_travel = False
        self.loading_zone = None
        self.source_fade = None
        self.game_visit = (self.host_session, self.zone_epoch, self.expected_zone) if self.invite.get("native_zones") else None
        if self.game_visit is not None:
            # Native world views clear on a new stock connection, even when the
            # destination, save scope, and pawn name all happen to be reused.
            self.prop_carry.close()
            self.stock_join_generation += 1
            if connected.get(NATIVE_RESIDENT_GUEST_STATUS) is True:
                self.world_loot.rebind_resident_connection()
                self.resident_avatar_view = resident_avatar.View()
                self.last_avatar_sent = None
                self.next_avatar_attempt = 0.
            self.empty_zone_retry.note_stock_join(self.game_visit, connected.get("sequence"), connected=True)
        self.empty_zone_retry.clear()

    async def leave_for_rejoin(self, state: dict, cover: str | None = None) -> bool:
        """Return true when a timed-out join completed before recovery could leave it."""
        if state.get("state") != "ready" or cover is not None:
            scoped_return = False
            if getattr(self.bridge, "resident_guest_lifecycle", False):
                scope = self.invite["character_id"].replace("-", "")
                scoped_return = getattr(self.bridge, "resident_guest_native_status", False) is True
                if scoped_return:
                    if cover is not None and self.game_visit and not self.source_fade:
                        await self.start_guest_zone_loading(self.game_visit, cover)
                    visit = self.host_session, self.zone_epoch, self.expected_zone
                    pending = self.pending_game_join
                    guard = (pending[2],) if pending and pending[0] == visit and pending[2] else ()
                    try:
                        left = await native_zone_rejoin.command_with_ack(
                            self.bridge, "native-resident-guest-return", scope, *guard, control=self.control)
                    except RuntimeError as error:
                        if not guard or str(error) != "The co-op guest return did not match its save scope":
                            raise
                        # Stock travel can finish returning before the guarded command runs.
                        left = self.bridge.snapshot()
                        previous_sequence = state.get("sequence")
                        if (self.pending_game_join != pending or not native_zone_rejoin.may_join(self, visit)
                                or not self._matches_pending_game_join(visit, left)
                                or type(previous_sequence) is not int or left["sequence"] <= previous_sequence
                                or not native_zone_rejoin.stock_title_ready(left)):
                            raise
                    if guard and left.get("ack", {}).get("message") == native_zone_rejoin.JOINED_BEFORE_RETURN:
                        await self.wait_game_link(2, visit=visit)
                        return True
                else:
                    presentation = (cover,) if cover is not None else ()
                    await self.bridge.command("native-guest-return-presentation", scope, *presentation)
                    arguments = ("covered",) if cover is not None else ()
                    left = await self.bridge.command("native-resident-guest-return", scope, *arguments)
            else:
                arguments = (MENU, cover) if cover is not None else ()
                left = await self.bridge.command("leave", *arguments)
            if scoped_return:
                # The compact receipt can confirm the original binding or its
                # retirement. Neither outcome allows a different save to settle.
                returned_scope = None if left.get("save_scope", scope) is None else scope

                def return_verified(snapshot):
                    return native_zone_rejoin.stock_title_ready(snapshot) and snapshot.get("save_scope") == returned_scope
            else:
                return_verified = native_zone_rejoin.stock_title_ready

            if return_verified(left):
                self.last_game = left
            elif scoped_return:
                self.last_game = await self.bridge.wait_for(
                    lambda snapshot: return_verified(snapshot) and snapshot["sequence"] > left["sequence"], timeout=15)
            else:
                self.last_game = await self.bridge.wait_for(lambda snapshot: snapshot["state"] == "ready"
                                                            and snapshot["sequence"] > left["sequence"], timeout=15)
        self.pending_game_join = None
        if cover is not None:
            self.control.event("native_zone_loading_transition", destination=cover,
                               cue=_zone_loading_cue(self.last_game, cover, "guest"),
                               covered=self.last_game.get("native_zone_loading_cover") == cover)
        return False

    async def reconcile_game(self) -> None:
        if self.stopping or self.check_host_end():
            return
        state = self.bridge.snapshot()
        if state is None:
            return
        self.last_game = state
        if not self.needs_travel and state.get("state") not in {"disconnected", "ready"}:
            return
        if not native_zone_rejoin.preserves_private_scope(self, state):
            return
        return_visit = self.host_session, self.zone_epoch, self.expected_zone
        if not native_zone_rejoin.may_join(self, return_visit):
            return
        pending_join = self.pending_game_join
        if pending_join and self._finish_pending_game_join(return_visit, state):
            return
        previous = self.game_visit
        if previous != return_visit and native_zone_rejoin.stop_after_title_returns(self, return_visit, state):
            return
        if (previous and self.needs_travel and self.host_session == previous[0] and self.zone_epoch != previous[1]
                and self.expected_zone != previous[2] and self.expected_zone in self.allowed_maps):
            destination = self.expected_zone
            if (self.zone_fade_from == previous[2] == state.get("map") and state.get("mode") == "client"
                    and state.get("state") in {"connected", "disconnected"}
                    and all(map(native_mindcore_carry.token, (self.host_session, previous[1], self.zone_epoch)))
                    and state.get("native_zone_loading_support") is True):
                visit = self.host_session, self.zone_epoch, destination
                fade_scope = previous, destination
                if not self.source_fade or self.source_fade[:2] != fade_scope:
                    await self.start_guest_zone_loading(previous, destination)
                if self.source_fade and self.source_fade[:2] == fade_scope:
                    remaining = self.source_fade[2] + STOCK_ZONE_FADE_SECONDS - time.monotonic()
                    if remaining > 0:
                        await asyncio.sleep(remaining)
                if self.stopping or self.check_host_end() or visit != (self.host_session, self.zone_epoch, self.expected_zone):
                    return
                current = self.bridge.snapshot()
                if not native_zone_rejoin.preserves_private_scope(self, current):
                    return
                state = current or state
            if await self.leave_for_rejoin(state, destination) is True:
                return
        else:
            try:
                if await self.leave_for_rejoin(state) is True:
                    return
            except (OSError, RuntimeError) as error:
                if (previous is not None or not native_zone_rejoin.may_join(self, return_visit)
                        or not self.initial_entry_retry.observe_return_error(self, return_visit, state,
                                                                            pending_join=pending_join)):
                    raise
                self.session_stop_reason = native_session_exit.GUEST_INITIAL_ATTACHMENT_FAILED
                self.stopping = True
                self.control.event("native_guest_initial_return_failed", zone_epoch=return_visit[1], map=return_visit[2],
                                   reason=str(error)[:200], attempts=self.initial_entry_retry.return_errors)
                raise native_zone_rejoin.InitialEntryFailed("The game could not recover the initial multiplayer connection") from error
        if not native_zone_rejoin.may_join(self, return_visit):
            return
        # For a connected visit, the stock leave can confirm a return that
        # had first appeared as a disconnect within the map.
        if previous == return_visit and native_zone_rejoin.stop_after_title_returns(self, return_visit, self.last_game):
            return
        if (self.last_game.get(NATIVE_RESIDENT_GUEST_STATUS) is True
                and self.initial_entry_retry.observe_return(self, return_visit, self.last_game, pending_join=pending_join)):
            self.session_stop_reason = native_session_exit.GUEST_INITIAL_ATTACHMENT_FAILED
            self.stopping = True
            self.control.event(self.session_stop_reason, zone_epoch=return_visit[1], map=return_visit[2],
                               attempts=self.initial_entry_retry.failures)
            raise native_zone_rejoin.InitialEntryFailed("The game could not finish joining after repeated attempts")
        reservation, epoch = self.native_return_reservation, self.zone_epoch
        early_retry = reservation is not None and self.native_return_retry_allowed
        try:
            await self.open_game_link(timeout=10 if early_retry else native_zone_rejoin.JOIN_WAIT,
                                      renew_endpoint=reservation is not None)
        except (TimeoutError, native_zone_rejoin.ReservedReturnToTitle):
            if not early_retry:
                raise
            await self.refresh_gameplay()
            current = native_zone_rejoin.reserved_return_frame(self, return_visit)
            if current is None:
                return
            if self.pending_game_join:
                if self._finish_pending_game_join(return_visit, current):
                    return
            elif current.get("state") == "connected" and current.get("map") == return_visit[2]:
                self._complete_game_link(current)
                return
            if self.native_return_reservation != reservation:
                return
            if not self.native_return_retry_allowed:
                # A visible stock connection may still be waiting for its exact pawn.
                await self.wait_game_link(8)
                return
            if native_zone_rejoin.stop_after_title_returns(self, return_visit, current):
                return
            if await self.leave_for_rejoin(current) is True:
                return
            if (self.native_return_reservation != reservation or not self.native_return_retry_allowed
                    or native_zone_rejoin.reserved_return_frame(self, return_visit) is None):
                return
            reply = await self.transport.request({"action": "retry-native-return", "zone_epoch": epoch,
                                                  "reservation": reservation}, timeout=6)
            if (self.native_return_reservation != reservation
                    or native_zone_rejoin.reserved_return_frame(self, return_visit) is None):
                return
            self.native_return_retry_allowed = False
            if reply.get("ok") is not True:
                raise RuntimeError("The host could not refresh this native return route")
            await self.open_game_link(timeout=12, renew_endpoint=True)

    async def recover(self) -> dict:
        if self.check_host_end():
            return {"resumed": False, "host_session_ended": True}
        result = await self.connect(timeout=4) if not self.transport.connected else {"resumed": False}
        await self.refresh_gameplay()
        if not self.stopping and not self.server_transitioning:
            await self.reconcile_game()
        return result

    def check_host_end(self) -> bool:
        if self.session_stop_reason in native_session_exit.GUEST_HOST_END_REASONS:
            return True
        if self.stopping:
            return False
        notice = self.transport.session_end
        if notice and notice[0] == self.host_session:
            self.session_stop_reason = (native_session_exit.HOST_INTERRUPTED
                                        if getattr(self.transport, "session_recovery", False) is True
                                        else "host_session_ended")
            self.stopping = True
            with contextlib.suppress(OSError):
                self.control.event(self.session_stop_reason, revision=notice[1])
            return True
        return False

    def check_host_unreachable(self) -> bool:
        if (self.stopping or self.suspended or not self.host_session
                or self.bridge.resident_guest_native_status is not True):
            self.host_link_lost_at = None
            return False
        route_closed = self.host_route_closed is not None and self.host_route_closed()
        # Before the first arrival, wait for the normal startup deadline unless
        # the authenticated Steam route has definitively closed.
        if not route_closed and (self.game_visit is None or self.transport.connected):
            self.host_link_lost_at = None
            return False
        now = time.monotonic()
        if self.host_link_lost_at is None:
            self.host_link_lost_at = now
        if not route_closed and now - self.host_link_lost_at < DEFAULT_RECONNECT_GRACE:
            return False
        self.session_stop_reason = native_session_exit.HOST_UNREACHABLE
        self.stopping = True
        with contextlib.suppress(OSError):
            details = {"disconnected_seconds": round(now - self.host_link_lost_at, 1)}
            if route_closed:
                details["host_route_closed"] = True
            self.control.event(self.session_stop_reason, **details)
        return True

    def reconnect_pause_scope(self) -> tuple[str, ...] | None:
        return None if self.transport.connected else self.native_bound_visit_scope()

    def native_bound_visit_scope(self) -> tuple[str, ...] | None:
        """Identify the stock guest binding while the control link is reattaching."""
        game = self.last_game
        pawn = game.get("native_guest_binding_pending") or game.get("pawns", {}).get("local", {}).get("name")
        character = self.invite.get("character_id", "")
        if (self.stopping or self.bridge.resident_guest_native_status is not True
                or self.needs_travel or self.server_transitioning or not self.host_session or not self.zone_epoch
                or not pawn or game.get("state") != "connected" or game.get("mode") != "client"
                or game.get("map") != self.expected_zone or game.get("server_connection") is not True
                or not character or game.get("save_scope") != character.replace("-", "")
                or self.game_visit != (self.host_session, self.zone_epoch, game.get("map"))):
            return None
        return self.control.generation, self.host_session, self.zone_epoch, pawn

    async def leave_reconnecting(self, operation_id: str) -> dict:
        if self.transport.connected:
            return await self.leave_session(operation_id)
        if self.check_host_end() or self.reconnect_pause_scope() is None:
            raise party.RuleError("native_session_leave_unavailable")
        self.session_stop_reason = native_session_exit.GUEST_LEFT_OFFLINE
        self.stopping = True
        return {"offline": True}

    async def leave_session(self, operation_id: str | None = None) -> dict:
        """Request an exact detached checkpoint before intentionally stopping this guest."""
        scope = self.stock_interaction_scope()
        if self.stock_inventory_job is not None and self.stock_inventory_job[0] == scope:
            # An intentional save-and-leave includes the pending backpack mutation.
            await self.stock_inventory_job[2]
        if self.wire_board and scope and self.last_game.get(NATIVE_RESIDENT_GUEST_STATUS) is True:
            await self.wire_board.poll_guest(self, active=True)
            await self.wire_board.flush_mutation(scope)
        # Trade settlements can depend on captured item state in this queue.
        await self.guest_personal_actions.flush(self)
        if self.shop_view:
            await self.shop_view.flush_mutation(self, scope)
        if self.resident_barter_view:
            await self.resident_barter_view.flush_mutation(scope)
        if scope is not None and self.stock_interaction_scope() == scope:
            # A locally completed move can still be waiting for its item report.
            if native_guest_drop.pending_stock_action(self, True):
                await self.poll_stock_inventory(True)
                if self.stock_inventory_job is not None and self.stock_inventory_job[0] == scope:
                    await self.stock_inventory_job[2]
                if native_guest_drop.pending_stock_action(self, True):
                    raise party.RuleError("native_personal_inventory_checkpoint_pending")
        if self.check_host_end() or self.stopping or not self.transport.game_access or not self.host_session or not self.zone_epoch:
            raise party.RuleError("native_session_leave_unavailable")
        if self.last_game.get("state") != "connected" or self.needs_travel or self.server_transitioning:
            raise party.RuleError("native_session_leave_unavailable")
        operation = uuid.uuid4().hex if operation_id is None else operation_id
        if not isinstance(operation, str) or not party.REQUEST_ID.fullmatch(operation):
            raise party.RuleError("invalid_operation_id")
        request = {"action": link.GUEST_LEAVE, "operation_id": operation, "target": self.zone_epoch}
        reply = await self.transport.request(request, timeout=link.checkpoint_action_timeout(request))
        if reply.get("ok") is not True:
            raise party.RuleError(reply.get("error", "native_session_leave_unavailable"))
        receipt = reply.get("guest_leave")
        if (type(receipt) is not dict or receipt.keys() != {"session_id", "zone_epoch", "character_id", "operation_id", "revision"}
                or (receipt["session_id"], receipt["zone_epoch"], receipt["character_id"], receipt["operation_id"])
                    != (self.host_session, self.zone_epoch, self.invite["character_id"], operation)
                or type(receipt["revision"]) is not int or receipt["revision"] <= 0):
            raise RuntimeError("The host did not confirm the exact guest checkpoint")
        confirmation = dict(request, action=link.GUEST_LEAVE_CONFIRM)
        confirmed = False
        try:
            acknowledged = await self.transport.request(confirmation, timeout=7)
            if acknowledged.get("ok") is True and acknowledged.get("guest_leave") == receipt:
                confirmed = True
            elif acknowledged.get("ok") is not True:
                raise party.RuleError(acknowledged.get("error", "native_session_leave_unavailable"))
            else:
                raise RuntimeError("The host did not confirm the exact guest departure")
        except link.LinkError:
            # The exact durable save is already acknowledged. If the retirement notice
            # is lost, the host preserves normal reconnect grace for this actor.
            pass
        self.session_stop_reason = "guest_left"
        self.stopping = True
        with contextlib.suppress(OSError):
            self.control.event("guest_left", revision=receipt["revision"], retirement_confirmed=confirmed)
        return {"revision": receipt["revision"], "retirement_confirmed": confirmed}

    async def gameplay_action(self, action: str, operation_id: str, target: str | None,
                              retained: dict | None = None, *, merchant: str | None = None,
                              defer_pickup_cue: bool = False, screen: int | None = None) -> dict:
        if not self.transport.connected or (action != "keep" and self.last_game.get("state") != "connected"):
            raise RuntimeError("game_connection_unavailable")
        area, epoch, session = self.last_game.get("map"), self.zone_epoch, self.host_session
        if action != "keep" and action not in _WIPE_TRAVEL_ACTIONS and (
                self.last_game.get("native_guest_binding_pending") or self.needs_travel or self.server_transitioning
                or self.expected_zone and area != self.expected_zone
                or self.game_visit and self.game_visit != (session, epoch, area)):
            raise RuntimeError("game_connection_unavailable")
        authored_visit = None
        door_visit = None
        crate_visit = None
        if self.last_game.get(NATIVE_RESIDENT_GUEST_STATUS) is True:
            if action == native_stock_door.ACTION:
                door_visit = self.stock_interaction_scope()
                if door_visit is None:
                    raise RuntimeError("stock_door_scope_unavailable")
            elif action in (native_crate_outcome.REPORT, native_loot.CLAIM):
                crate_visit = self.stock_interaction_scope()
                if crate_visit is None:
                    raise RuntimeError("native_loot_outcome_scope_unavailable")
        if action == native_authored_pickup.ACTION:
            if pawn := self.last_game.get("pawns", {}).get("local", {}).get("name"):
                authored_visit = session, epoch, area, pawn
            target = native_authored_pickup.request_target(target, self.zone_epoch)
        elif ((action == native_loose_pickup.CLAIM and native_loose_pickup.target_path(target))
              or (action == native_mushrooms.CLAIM and isinstance(target, str) and party.REQUEST_ID.fullmatch(target))):
            target = f"{target}@{self.zone_epoch}"
        elif action == native_guest_melee.SWING:
            target = native_guest_melee.request_target(target, self.zone_epoch)
        elif action == native_host_dig_live.GUEST_ACTION:
            target = native_host_dig_live.request_target(target, self.zone_epoch)
        elif (action in native_loot.PRY_TOOL_ACTIONS.values()
              or action in (native_stock_door.ACTION, *native_stock_switch.ACTIONS, native_critters.ACTION,
                            native_host_dig_live.COLLECT)
              or action in native_stock_door.PRY_ACTIONS.values()):
            target = f"{self.zone_epoch}@{target}"
        native_reload = None
        if action == native_guest_weapon.RELOAD and self.last_game.get(NATIVE_RESIDENT_GUEST_STATUS) is True:
            visit = self.stock_interaction_scope()
            if visit is None or not isinstance(target, str):
                raise RuntimeError("native_guest_reload_visit_unavailable")
            parts = target.split("@")
            selected_round = (len(parts) == 4 and parts[2] in {"primary", "loki"}
                              and parts[3] in guest_weapon_profiles.AMMO_BY_PATH)
            same_round = len(parts) in (2, 3) and parts[2:] in ([], ["loki"])
            if (not (selected_round or same_round) or not native_guest_weapon.GUID.fullmatch(parts[0])
                    or parts[1] != epoch):
                raise ValueError("native_guest_reload_stock_round_required")
            self.native_reload_projection_sequence += 1
            native_reload = visit, self.native_reload_projection_sequence
            if same_round:
                target = f"{target}@{native_guest_weapon.SAME_AMMO}"
        request = {"action": action, "operation_id": operation_id, "target": target}
        if action not in _WIPE_TRAVEL_ACTIONS:
            request["zone_epoch"] = epoch
        if merchant is not None:
            request["merchant"] = merchant
        if screen is not None:
            request["screen"] = screen
        if action == "keep":
            request["retained"] = retained
        timeout = link.checkpoint_action_timeout(request) or (7 if action in GUEST_NATIVE_ACTIONS else 4)
        timed = action in _TIMED_INTERACTIONS
        if timed:
            self.control.event("guest_interaction_sent", action=action, operation_id=operation_id)
        timing = interaction_timing.active.get()
        category = _INTERACTION_CATEGORIES.get(action) if timing else None
        pending = self.transport.request(request, timeout=timeout)
        reply = await (timing.guest_request(category, pending) if category else pending)
        if timed:
            self.control.event("guest_interaction_received", action=action, operation_id=operation_id, ok=reply.get("ok"))
        if not reply.get("ok"):
            raise ValueError(reply.get("error", "interaction_refused"))
        if (self.last_game.get("map"), self.zone_epoch, self.host_session) == (area, epoch, session) and epoch:
            if native_reload is not None and isinstance(weapon := reply.get("native_guest_weapon"), dict):
                visit, revision = native_reload
                try:
                    projected = await native_guest_weapon.project_ordinary_reload(self, visit, operation_id, revision, weapon)
                except (OSError, RuntimeError, ValueError) as error:
                    self.control.event("native_guest_reload_projection_unavailable", operation_id=operation_id,
                                       reason=str(error))
                else:
                    if projected is not None:
                        reply[native_guest_weapon.RELOAD_PROJECTION] = projected
                        if clip := projected.get("clip"):
                            self.control.event("native_guest_reload_view_played", operation_id=operation_id, clip=clip)
            elif action == native_guest_weapon.RELOAD and isinstance(weapon := reply.get("native_guest_weapon"), dict):
                pawn = self.last_game.get("pawns", {}).get("local", {}).get("name")
                guid, previous = weapon.get("guid"), weapon.get("before")
                if (pawn and weapon.get("map") == area and isinstance(guid, str)
                        and native_guest_weapon.GUID.fullmatch(guid) and type(previous) is int):
                    self.guest_ui.queue_stock_inventory(self)
                    view_mode = ("loki",) if weapon.get("status") == "underbarrel_equipped" else ()
                    try:
                        local_view = await self.bridge.command("native-guest-weapon-reload-view",
                                                               area, pawn, guid, str(previous), *view_mode, timeout=1.5)
                    except (OSError, RuntimeError, TimeoutError) as error:
                        self.control.event("native_guest_reload_view_unavailable", reason=str(error))
                    else:
                        if clip := local_view.get("ack", {}).get("message"):
                            self.control.event("native_guest_reload_view_played", operation_id=operation_id, clip=clip)
            if (action in ("native-loot-open", native_crate_outcome.REPORT)
                    and (crate_visit is None or self.stock_interaction_scope() == crate_visit)
                    and self.crate_roll_view.accept(self.gameplay, (session, epoch, area), reply)):
                self.world_loot_wake.set()
            placed = reply.get("native_authored_pickup_claim")
            if (authored_visit is not None and isinstance(placed, dict)
                    and self.stock_interaction_scope() == authored_visit):
                source = target.partition("@")[0] if target else None
                profile = native_authored_pickup.SOURCES.get(source)
                if profile and (placed.get("source"), placed.get("map"), placed.get("actor"), placed.get("owner")) == (
                        source, area, profile[1], self.invite["character_id"]):
                    await self.cancel_gameplay_snapshot()
                    if self.stock_interaction_scope() == authored_visit:
                        claims = self.gameplay.setdefault(native_authored_pickup.STATE_KEY, {})
                        claims[source] = placed
                        try:
                            await native_authored_pickup.project(self, self.bridge, {source: placed}, scope=authored_visit)
                        except (OSError, RuntimeError) as error:
                            self.control.event("native_authored_pickup_projection_deferred", reason=str(error))
                        if self.stock_interaction_scope() == authored_visit:
                            self.guest_ui.queue_stock_inventory(self)
            claimed = reply.get(native_loose_pickup.PROOF)
            if action == native_loose_pickup.CLAIM and isinstance(claimed, dict):
                path = native_loose_pickup.target_path(target.partition("@")[0]) if target else None
                if path and (claimed.get("map"), claimed.get("actor"), claimed.get("epoch")) == (area, path, epoch):
                    self.loose_pickup_view.confirm(self.gameplay, (session, epoch, area), path)
            if target and (door_visit is None or self.stock_interaction_scope() == door_visit) and (
                    action == native_stock_door.ACTION or action in native_stock_door.PRY_ACTIONS.values()
                    or action == native_loot.LOCKPICK and native_stock_door.DELTA in reply):
                actor = (target.split("@", 2)[1] if action == native_loot.LOCKPICK
                         else target.rsplit("@", 1)[-1].partition("|")[0])
                if (self.last_game.get("map"), self.zone_epoch, self.host_session) == (area, epoch, session):
                    delta = self.stock_door_view.accept(self.gameplay, reply.get(native_stock_door.DELTA),
                                                        area, epoch, actor)
                else:
                    delta = None
                if delta and door_visit is not None:
                    await self.project_resident_stock_doors(delta, door_visit, immediate=True)
                elif delta and not self.needs_travel and not self.server_transitioning:
                    game = self.last_game
                    try:
                        projected = await native_stock_door.project(self.bridge, game, delta, epoch)
                        if self.last_game is game and (self.zone_epoch, self.host_session) == (epoch, session):
                            self.last_game = projected
                    except (OSError, RuntimeError, TimeoutError) as error:
                        self.control.event("native_stock_door_projection_deferred", reason=str(error))
            if target and action in native_stock_switch.ACTIONS and action != native_stock_switch.REPORT:
                try:
                    await native_stock_switch.apply_interaction(
                        self, reply.get(native_stock_switch.KEY), target.split("@", 1)[1],
                        media_clock=reply.get(native_stock_switch.MEDIA_CLOCK))
                except (OSError, RuntimeError, TimeoutError) as error:
                    self.control.event("native_stock_switch_projection_deferred", reason=str(error))
        cue = reply.pop(native_pickup_audio.KEY, None)
        if action == native_authored_pickup.ACTION and (
                authored_visit is None or self.stock_interaction_scope() != authored_visit):
            cue = None
        if isinstance(cue, dict) and isinstance(rows := cue.get("cues"), list) and len(rows) == 1:
            if isinstance(rows[0], list) and len(rows[0]) == 3 and rows[0][0] == operation_id:
                if defer_pickup_cue:
                    reply[native_pickup_audio.KEY] = cue
                else:
                    game = self.last_game
                    heard = await self.pickup_playback.sync(
                        self.bridge, self.control, game, cue, self.zone_epoch, self.host_session)
                    if self.last_game is game and (authored_visit is None or self.stock_interaction_scope() == authored_visit):
                        self.last_game = heard
        return {key: value for key, value in reply.items() if key != "ok"}

    async def service_reload_input(self, active: bool, game: dict | None = None) -> None:
        game = self.last_game if game is None else game
        intent = game.get("native_guest_reload_intent", {})
        sequence = intent.get("sequence")
        fresh = type(sequence) is int and self.last_reload_intent < sequence < 2**53
        if fresh:
            self.tube_reload = None
        elif self.tube_reload is None:
            return

        area = game.get("map")
        pawn = game.get("pawns", {}).get("local", {}).get("name")
        if not active or self.stopping or not self.host_session or not self.zone_epoch or not pawn:
            self.tube_reload = None
            if fresh:
                self.last_reload_intent = sequence
            return
        if fresh and ((intent.get("map"), intent.get("pawn")) != (area, pawn)
                      or not native_gold.valid_guid(intent.get("guid")) or intent.get("barrel") not in {"primary", "loki"}):
            self.last_reload_intent = sequence
            return

        equipment = self.gameplay.get("native_equipped_weapon", {})
        kind, receiver = equipment.get("kind"), equipment.get("guid")
        selected = intent.get("guid") if fresh else receiver
        if fresh and selected != receiver:
            # The live local intent disappears when its exact weapon changes.
            # Allow the host's equipment snapshot to catch up while it still exists.
            return
        underbarrel = fresh and intent.get("barrel") == "loki"
        magazine = guest_weapon_profiles.SINGLE_RELOAD_MAGAZINES.get(kind) if not underbarrel else None
        scope = self.host_session, self.zone_epoch, area, pawn, receiver
        ordinary = game.get(NATIVE_RESIDENT_GUEST_STATUS) is True
        primary = game.get("native_guest_primary_scope", {})
        pump_trigger_held = (magazine and primary.get("pump_trigger_held")
                             and (primary.get("map"), primary.get("pawn"), primary.get("guid")) == (area, pawn, receiver))
        if magazine and (pump_trigger_held or self.gameplay.get("players", {}).get(self.viewer_role, {}).get("downed")
                         or game.get("native_inventory_view", {}).get("state") == "stock"):
            self.tube_reload = None
            if fresh:
                self.last_reload_intent = sequence
            return
        if ordinary:
            local = game.get("native_guest_equipment_selection", {})
            if (local.get("map"), local.get("pawn"), local.get("guid")) != (area, pawn, receiver):
                self.tube_reload = None
                return
        elif magazine and self.primary_scope != (area, pawn, receiver, kind):
            self.tube_reload = None
            return

        step = 0
        if not fresh:
            saved_scope, sequence, step, due = self.tube_reload
            if not magazine or saved_scope != scope or time.monotonic() - self.gameplay_seen >= 2:
                self.tube_reload = None
                return
            if time.monotonic() < due:
                return
        self.tube_reload = None
        if fresh:
            self.last_reload_intent = sequence

        operation_key = f"{self.host_session}:{self.zone_epoch}:{pawn}:reload:{sequence}"
        if step:
            operation_key += f":{step}"
        operation = uuid.uuid5(self.bridge.input_namespace, operation_key).hex
        target = f"{selected}@{self.zone_epoch}"
        ammo = intent.get("ammo_class") if fresh else None
        if ammo:
            target += f"@{'loki' if underbarrel else 'primary'}@{ammo}"
        elif underbarrel:
            target += "@loki"
        captured = intent.get("captured_ms") if fresh else None
        input_source = "memory_input" if captured is not None else "stock_status" if fresh else "tube_continuation"
        timing = {"capture_to_send_ms": max(0, round(time.time() * 1000) - captured)} if captured is not None else {}
        try:
            result = await native_guest_weapon.request_stock_reload(
                self, scope, game.get("save_scope") if ordinary else None, operation, target)
            self.control.event("native_guest_reload_input", operation_id=operation, sequence=sequence,
                               input_source=input_source, **timing, **result)
        except (ValueError, OSError, RuntimeError) as error:
            self.control.event("native_guest_reload_input_rejected", operation_id=operation, sequence=sequence, reason=str(error))
            return
        proof = result.get("native_guest_weapon", {})
        if (magazine and (not ordinary or native_guest_weapon.RELOAD_PROJECTION in result)
                and proof.get("guid") == receiver and proof["after"] < magazine.capacity and proof["reserve_after"] > 0):
            # The stock pump graph uses a half-second insert cadence and stops
            # when either the tube fills or the matching reserve is exhausted.
            self.tube_reload = scope, sequence, step + 1, time.monotonic() + 0.5

    def primary_input_context(self, active: bool, game: dict):
        member = self.gameplay.get("players", {}).get(self.viewer_role, {})
        equipment = self.gameplay.get("native_equipped_weapon", {})
        area, host_pawn, guid, kind = (equipment.get(key) for key in ("map", "pawn", "guid", "kind"))
        camera_quest = equipment.get("quest")
        stock_photo = camera_quest == native_turret_photo.STOCK_SCOPE
        camera = kind == "camera" and (stock_photo or area == DEAD_BRIDGE and camera_quest == native_turret_photo.QUEST_ID)
        melee = native_guest_melee.is_equipped(equipment, area, guid)
        pawn = game.get("pawns", {}).get("local", {}).get("name")
        # Cooked authority and autonomous pawns have independent object names.
        eligible = (active and not self.stopping and self.host_session and self.zone_epoch
                    and time.monotonic() - self.gameplay_seen < 2
                    and member.get("character_id") == self.invite["character_id"] and member.get("downed") is False
                    and self.gameplay.get("wipe") is None and area == game.get("map") and pawn and host_pawn
                    and native_gold.valid_guid(guid) and (camera or melee or kind == native_host_dig_live.GUEST_KIND
                                                        or kind in native_loot.PRY_TOOL_ACTIONS
                                                        or kind in native_guest_weapon.FIRE_CLASSES))
        return ((area, pawn, guid, kind) if eligible else None), equipment

    async def sync_primary_scope(self, active: bool) -> None:
        if not self.guest_primary_input or self.last_game.get(NATIVE_RESIDENT_GUEST_STATUS) is True:
            return
        scope, equipment = self.primary_input_context(active, self.last_game)
        kind = equipment.get("kind")
        extra = ()
        if scope and kind == "camera":
            extra = (equipment["quest"],)
        elif scope and kind in native_smg_hold.HOLD_KINDS and equipment.get("fire_mode") in native_guest_weapon.FIRE_MODES:
            extra = (equipment["fire_mode"],)
        request = (self.host_session, self.zone_epoch, scope, extra) if scope else None
        now = time.monotonic()
        if (scope and (request != self.primary_request or now >= self.next_primary_renewal)) or (not scope and self.primary_scope):
            self.primary_request = request
            try:
                command = ("native-guest-primary-scope", *scope, *extra) if scope else ("native-guest-primary-clear",)
                self.last_game = await self.bridge.command(*command, timeout=2)
                observed = self.last_game.get("native_guest_primary_scope", {})
                if scope and tuple(observed.get(key) for key in ("map", "pawn", "guid", "kind")) != scope:
                    raise RuntimeError("The native primary input scope did not match the host's weapon")
                self.primary_scope = scope
                self.next_primary_renewal = time.monotonic() + 0.8
            except (OSError, RuntimeError) as error:
                self.primary_scope = None
                self.next_primary_renewal = now + 0.8
                self.control.event("native_guest_primary_scope_rejected", reason=str(error))
            # An inventory settlement can replace the magazine while the scope command is in flight.
            scope, equipment = self.primary_input_context(active, self.last_game)
            kind = equipment.get("kind")
        if not scope:
            self.primary_magazine = None
            self.primary_request = None
        elif scope == self.primary_scope and kind in native_guest_weapon.FIRE_CLASSES:
            rounds = equipment.get("rounds")
            if type(rounds) is int and 0 <= rounds <= 4096:
                ammo = equipment.get("ammo_class")
                if not native_guest_weapon.valid_mounted_ammo(kind, ammo):
                    ammo = None
                shells, shell = equipment.get("underbarrel_rounds"), equipment.get("underbarrel_ammo")
                underbarrel = (shells, shell) if (
                    kind in native_guest_weapon.LOKI_KINDS and type(shells) is int and 0 <= shells <= 4
                    and isinstance(shell, str) and shell in native_guest_weapon.LOKI_AMMO
                ) else None
                barrel = equipment.get("barrel_mode") if underbarrel else None
                if barrel not in native_guest_weapon.BARREL_MODES:
                    barrel = None
                magazine = self.host_session, self.zone_epoch, scope, rounds, ammo, underbarrel, barrel
                attempt = magazine, self.gameplay_seen
                if self.primary_magazine != magazine and self.primary_magazine_attempt != attempt:
                    self.primary_magazine_attempt = attempt
                    try:
                        payload = (str(rounds),)
                        if underbarrel:
                            payload += (ammo or "-", str(underbarrel[0]), underbarrel[1])
                            if barrel:
                                payload += (barrel,)
                        elif ammo:
                            payload += (ammo,)
                        self.last_game = await self.bridge.command("native-guest-weapon-magazine", *scope, *payload, timeout=2)
                        self.primary_magazine = magazine
                    except (OSError, RuntimeError) as error:
                        self.control.event("native_guest_magazine_projection_deferred", reason=str(error))

    async def service_primary_input(self, active: bool, game: dict) -> None:
        if not self.guest_primary_input:
            return
        scope, equipment = self.primary_input_context(active, game)
        visit = self.host_session, self.zone_epoch
        scope = scope if scope == self.primary_scope else None
        if self.melee_input:
            await self.melee_input.service(scope)
        inputs = self.bridge.native_primary_input_requests()
        if shovel := game.get(native_host_dig_live.GUEST_INTENT):
            inputs.append(shovel)
        for sequence, event_area, event_pawn, event_guid, event_kind, *extra in sorted(inputs, key=lambda edge: edge[0]):
            if sequence <= self.last_primary_intent:
                continue
            self.last_primary_intent = sequence
            stock_scope = self.stock_interaction_scope()
            if (scope != (event_area, event_pawn, event_guid, event_kind) or scope != self.primary_scope
                    or stock_scope != (*visit, event_area, event_pawn)
                    or self.primary_input_context(active, self.last_game)[0] != scope):
                continue
            self.tube_reload = None
            operation = uuid.uuid5(self.bridge.input_namespace, f"{self.host_session}:{self.zone_epoch}:{event_pawn}:primary:{sequence}").hex
            if event_kind in native_guest_melee.KINDS:
                action, event = native_guest_melee.SWING, "native_guest_melee_input"
            elif event_kind == native_host_dig_live.GUEST_KIND:
                action, event = native_host_dig_live.GUEST_ACTION, "native_guest_dig_input"
            elif event_kind == "camera":
                action = (native_turret_photo.STOCK_SHUTTER if equipment.get("quest") == native_turret_photo.STOCK_SCOPE
                          else native_turret_photo.SHUTTER)
                event = "native_guest_camera_shutter"
            elif event_kind in native_loot.PRY_TOOL_ACTIONS:
                if not extra:
                    continue
                container = native_loot.lockable_container(extra[0], event_area)
                actions = native_loot.PRY_TOOL_ACTIONS if container else native_stock_door.PRY_ACTIONS
                action = actions[event_kind]
                event = f"native_guest_{event_kind}_input" if container else f"native_guest_door_{event_kind}_input"
            else:
                action, event = "native-guest-weapon-fire", "native_guest_primary_input"
            try:
                if action == native_turret_photo.STOCK_SHUTTER:
                    if not extra:
                        continue
                    selection = f"{event_guid}@{self.zone_epoch}@{extra[0]}"
                elif extra and event_kind in native_guest_weapon.FIRE_CLASSES:
                    selection = f"{event_guid}@{self.zone_epoch}@{extra[0]}"
                else:
                    selection = f"{event_guid}@{extra[0]}" if extra else event_guid
                result = await self.gameplay_action(action, operation, selection)
                self.control.event(event, operation_id=operation, sequence=sequence, **result)
            except (ValueError, OSError, RuntimeError) as error:
                self.control.event(event + "_rejected", operation_id=operation, sequence=sequence, reason=str(error))

    async def service_crate_interaction(self, scope, *, schedule=None, schedule_lockpick=None) -> None:
        if not self.invite.get("native_loot_input"):
            return
        session, epoch = self.host_session, self.zone_epoch
        drained_us = time.monotonic_ns() // 1000 if self.trace_crate_timing else None
        if self.last_game.get(NATIVE_RESIDENT_GUEST_STATUS) is True:
            if scope is None or self.stock_interaction_scope() != scope:
                return
            await self.service_lockpick_results(scope, self.bridge.native_crate_inputs(), schedule=schedule_lockpick)
            if self.stock_interaction_scope() != scope or self.last_game.get(NATIVE_RESIDENT_GUEST_STATUS) is not True:
                return
            save_scope = self.last_game.get("save_scope")
            intents = [(sequence, crate, "stock", "resident_stock_input", outcome)
                       for host_session, visit, selected, area, pawn, sequence, crate, outcome
                       in self.bridge.resident_crate_presses()
                       if scope == (host_session, visit, area, pawn) and selected == save_scope
                       and native_crate_outcome.supported(crate, area, resident=True)]
        else:
            inputs, local_outcomes = split_crate_input_outcomes(self.last_game, self.bridge.native_crate_inputs())
            await self.service_lockpick_results(scope, inputs, schedule=schedule_lockpick)
            intents = [(*intent, local_outcomes.get(intent[:2]))
                       for intent in self.crate_intents.take(self.last_game, inputs)]
        for sequence, crate, _, source, outcome in intents:
            if scope is None or self.stock_interaction_scope() != scope:
                continue
            operation = uuid.uuid5(self.bridge.input_namespace,
                                   f"{session}:{epoch}:{self.invite['character_id']}:crate:{sequence}:{crate}").hex
            if drained_us is not None:
                self.control.event("native_crate_input_timing", crate=crate, sequence=sequence, operation_id=operation,
                                   worker_input_drained_us=drained_us)
            if schedule is None:
                await self.finish_crate_interaction(scope, operation, crate, sequence, source, outcome)
            else:
                schedule(scope, operation, crate, sequence, source, outcome)

    async def finish_crate_interaction(self, scope, operation, crate, sequence, source, outcome):
        if self.stock_interaction_scope() != scope:
            return
        resident = self.last_game.get(NATIVE_RESIDENT_GUEST_STATUS) is True
        try:
            result = await self.open_stock_crate(scope, operation, crate, sequence, outcome)
            self.control.event("native_stock_crate_interaction", sequence=sequence, operation_id=operation,
                               crate=crate, input_source=source, **result)
        except (ValueError, OSError, RuntimeError) as error:
            self.control.event("native_stock_crate_interaction_rejected", sequence=sequence, operation_id=operation,
                               crate=crate, input_source=source, reason=str(error))
            if not resident and self.bridge.local_bridge is not None and self.stock_interaction_scope() == scope:
                with contextlib.suppress(OSError, RuntimeError, TimeoutError):
                    await self.bridge.command("native-loot-crate-preview-cancel", crate, str(sequence),
                                              timeout=.3, update_status=False)
        else:
            roll = self.gameplay.get(native_loot.STATE_KEY, {}).get(crate)
            if (not resident and self.bridge.local_bridge is not None and self.stock_interaction_scope() == scope
                    and roll is not None and roll == result.get("native_loot_roll")):
                self.crate_lids.prioritize(crate, scope)

    async def open_stock_crate(self, scope, operation, crate, sequence, local_outcome=None):
        area, epoch = scope[2], scope[1]
        resident = self.last_game.get(NATIVE_RESIDENT_GUEST_STATUS) is True

        async def unavailable():
            if resident:
                raise party.RuleError("native_loot_outcome_unavailable")
            return await self.gameplay_action("native-loot-open", operation, crate)

        def prepare_report(frame):
            outcome = frame.get("outcome")
            if outcome is None:
                return None
            report = native_crate_outcome.report_body(epoch, crate, outcome)
            if len(report.encode("utf-8")) > native_crate_outcome.MAX_REPORT_BYTES:
                return None
            try:
                native_crate_outcome.decode_report(report, area, resident=resident)
            except party.RuleError as error:
                self.control.event("native_loot_outcome_local_payload_unavailable", crate=crate, reason=str(error))
                return None
            return outcome, report

        if self.bridge.local_bridge is None or not native_crate_outcome.supported(crate, area, resident=resident):
            return await unavailable()
        if self.stock_interaction_scope() != scope:
            raise ValueError("The stock crate visit changed")
        if isinstance(local_outcome, native_crate_outcome.Refused):
            raise local_outcome
        prepared = prepare_report(local_outcome) if local_outcome is not None else None
        from_input = prepared is not None
        if prepared is None and (resident or local_outcome is None):
            # In the resident path LOCAL_ROLL only reads the saved result of this press.
            frame = await self.bridge.command(native_crate_outcome.LOCAL_ROLL, crate, str(sequence),
                                              timeout=3, update_status=False)
            if self.stock_interaction_scope() != scope:
                raise ValueError("The stock crate visit changed")
            prepared = prepare_report(frame)
        if prepared is None:
            return await unavailable()
        outcome, report = prepared
        local_roll = native_crate_outcome.observed_roll(crate, area, self.invite["character_id"], operation, outcome)
        if resident and (metadata := self.resident_world_loot_metadata(scope)):
            self.world_loot.note_local_crate_open(scope[0], metadata, local_roll)
        settlement = asyncio.get_running_loop().create_future()
        self.provisional_crate_rolls[crate] = scope, local_roll, settlement
        timing = {"worker_projection_wake_us": time.monotonic_ns() // 1000} if self.trace_crate_timing else {}
        self.world_loot_wake.set()
        self.control.event("native_loot_locally_rolled", crate=crate, operation_id=operation,
                           item_count=len(local_roll["items"]),
                           outcome_source="memory_input" if from_input else "bridge_command", **timing)
        settled = None
        try:
            for attempt in range(4):
                if self.stock_interaction_scope() != scope:
                    raise party.RuleError("native_loot_outcome_scope_unavailable")
                try:
                    result = await self.gameplay_action(native_crate_outcome.REPORT, operation, report)
                except link.LinkError:
                    if not resident or attempt == 3:
                        raise
                    # The host may already have accepted this exact roll.
                    await asyncio.sleep(.05)
                    continue
                except ValueError as error:
                    if resident:
                        if attempt == 3 or str(error) not in (
                                native_loot.REPLENISHMENT_PENDING, "native_loot_bridge_busy",
                                "native_actions_busy", "game_snapshot_unavailable"):
                            raise
                        # Keep the local loot and the original operation while the host catches up.
                        await asyncio.sleep(.05)
                        continue
                    if not str(error).startswith("native_loot_import_") or self.stock_interaction_scope() != scope:
                        raise
                    result = await self.gameplay_action("native-loot-open", operation, crate)
                break
            accepted = result.get("native_loot_roll")
            if not isinstance(accepted, dict) or (accepted.get("map"), accepted.get("crate")) != (area, crate):
                raise RuntimeError("The host returned a different crate outcome")
            # A dependent pickup can use the exact receipt before the next
            # world snapshot arrives. The host still checks its roll identity.
            if (self.stock_interaction_scope() == scope and accepted.get("id") == local_roll["id"]
                    and accepted.get("items") == local_roll["items"]):
                settled = local_roll["id"]
            return result
        finally:
            settlement.set_result(settled)
            del self.provisional_crate_rolls[crate]
            self.world_loot_wake.set()

    async def service_lockpick_results(self, scope, inputs, *, schedule=None) -> None:
        if scope is None or self.stock_interaction_scope() != scope:
            return
        _, _, area, pawn = scope
        outcomes = {row["sequence"]: row for row in self.last_game.get(native_loot.LOCKPICK_INPUTS, ())}
        resident = self.last_game.get(NATIVE_RESIDENT_GUEST_STATUS) is True
        prefix = native_loot.LOCKPICK_RESIDENT_INPUT if resident else b"loot-lockpick\t"
        for record in inputs:
            if not record.startswith(prefix):
                continue
            try:
                fields = record.decode("ascii").rstrip("\r\n").split("\t")
                if resident:
                    row = native_loot.parse_resident_lockpick(fields)
                    if (row["session"], row["epoch"], row["scope"]) != (
                        scope[0], scope[1], self.last_game.get("save_scope")
                    ):
                        continue
                else:
                    row = native_loot.parse_lockpick(fields)
            except ValueError:
                continue
            outcomes[row["sequence"]] = row
        for sequence, row in sorted(outcomes.items()):
            if sequence <= self.last_lockpick_result or (row["map"], row["pawn"]) != (area, pawn):
                continue
            if self.stock_interaction_scope() != scope:
                return
            self.last_lockpick_result = sequence
            crate = row["crate"]
            hinged = row["kind"] == "door" if resident else native_loot.lockpick_door(crate, area)
            if schedule is not None and not schedule(row, local_feedback=not hinged and not resident):
                self.control.event("native_guest_lockpick_rejected", sequence=sequence, reason="stock_lockpick_backlog_full")
                continue
            unlocked = row["unlocked"] == "1"
            if unlocked and not hinged:
                self.pending_lockpick_unlocks[sequence] = crate
            if schedule is not None:
                continue
            try:
                # Containers have a local stock result. Hinged doors apply the host's result.
                if not hinged and not resident:
                    await self.show_lockpick_feedback(crate, unlocked, hinged=False)
                await self.finish_lockpick_result(scope, row)
            finally:
                self.pending_lockpick_unlocks.pop(sequence, None)

    async def finish_lockpick_result(self, scope, row) -> None:
        session, epoch, area, pawn = scope
        crate, sequence = row["crate"], row["sequence"]
        resident = "kind" in row
        hinged = row["kind"] == "door" if resident else native_loot.lockpick_door(crate, area)
        unlocked = row["unlocked"] == "1"
        operation = uuid.uuid5(self.bridge.input_namespace, f"{session}:{epoch}:{pawn}:lockpick:{sequence}").hex
        target = "@".join((epoch, *(row[key] for key in ("crate", "guid", "unlocked", "quantity", "spent"))))
        if resident:
            target += "@" + row["kind"]
        try:
            if self.stock_interaction_scope() != scope:
                return
            started = time.monotonic()
            result = await self.gameplay_action(native_loot.LOCKPICK, operation, target)
            elapsed = round(1000 * (time.monotonic() - started))
            proof = result.get(native_loot.LOCKPICK_RESULT, {})
            if (proof.get("map"), proof.get("crate"), proof.get("guid")) == (area, crate, row["guid"]):
                if "reported_remaining" in proof and self.stock_interaction_scope() == scope:
                    self.guest_ui.queue_stock_inventory(self)
                if not hinged and proof.get("locked") is False and self.stock_interaction_scope() == scope:
                    await self.cancel_gameplay_snapshot()
                    if self.stock_interaction_scope() == scope:
                        self.gameplay.setdefault(native_loot.VEHICLE_LOCKS, {})[crate] = False
                if hinged and not resident and self.stock_interaction_scope() == scope:
                    await self.show_lockpick_feedback(crate, unlocked, hinged=True)
            self.control.event("native_guest_lockpick", sequence=sequence, milliseconds=elapsed, **result)
        except (ValueError, OSError, RuntimeError) as error:
            self.control.event("native_guest_lockpick_rejected", sequence=sequence, reason=str(error))

    async def show_lockpick_feedback(self, crate: str, unlocked: bool, *, hinged: bool) -> None:
        action = "native-stock-door-lockpick-feedback" if hinged else "native-loot-lockpick-feedback"
        event = action.replace("-", "_")
        try:
            view = await self.bridge.command(action, crate, "picked" if unlocked else "broken",
                                             timeout=1, update_status=False)
        except (OSError, RuntimeError) as error:
            self.control.event(event + "_unavailable", actor=crate, reason=str(error))
        else:
            self.control.event(event + "_played", actor=crate, message=view["ack"]["message"])

    async def service_broker_input(self, active: bool) -> None:
        if not self.invite.get("native_broker_input"):
            return
        rows = self.bridge.native_broker_requests()
        if not rows or not active or self.stopping or not self.host_session or not self.zone_epoch:
            return
        sequence, area, pawn, station = rows[-1]
        proof = self.last_game.get("native_broker_input", {})
        if (sequence <= self.last_broker_intent or area != native_broker.BLACK_MARKET or self.last_game.get("map") != area
                or station != native_broker.STATION or pawn != self.last_game.get("pawns", {}).get("local", {}).get("name")
                or (proof.get("map"), proof.get("pawn"), proof.get("station"), proof.get("sequence")) != (area, pawn, station, sequence)
                or proof.get("state") not in ("queued", "fixture_queued")):
            return
        self.last_broker_intent = sequence
        operation = uuid.uuid5(self.bridge.input_namespace, f"{self.host_session}:{self.zone_epoch}:{pawn}:broker:{sequence}").hex
        try:
            result = await self.gameplay_action(native_broker.INTERACT, operation, station)
            self.control.event("native_stock_broker_interaction", operation_id=operation, sequence=sequence, **result)
        except (ValueError, OSError, RuntimeError) as error:
            self.control.event("native_stock_broker_interaction_rejected", operation_id=operation, sequence=sequence, reason=str(error))

    async def cancel_stock_inventory(self) -> None:
        if self.stock_inventory_job is not None:
            _, _, request = self.stock_inventory_job
            self.stock_inventory_job = None
            request.cancel()
            with contextlib.suppress(asyncio.CancelledError):
                await request

    async def poll_stock_inventory(self, active: bool, *, previews_only=False) -> bool:
        """Run one ordered stock backpack operation without blocking gameplay updates."""
        visit = self.stock_interaction_scope() if active and not self.suspended and self.transport.game_access else None
        if self.stock_inventory_job is not None:
            source, layout, request = self.stock_inventory_job
            if source != visit:
                await self.cancel_stock_inventory()
            elif request.done():
                self.stock_inventory_job = None
                await request
            else:
                return layout
        if visit is None:
            if not previews_only:
                self.bridge.native_inventory_view_requests()
            return False
        action = native_guest_drop.pending_stock_action(self, active)
        if action is not None and (action["area"], action["pawn"]) != visit[2:]:
            action = None
        layout = action is not None and action.get("layout_preview") is not None
        # Settle captured ammo and hits before a competing backpack receipt
        # can restore an old count or remove the weapon needed by the hit.
        if action and native_resident_combat.pending_inventory_combat(self, action):
            return layout
        if action and (layout or not previews_only):
            work = native_guest_drop.service_stock_view(self, active, visit=visit)
        elif not previews_only and (requests := self.bridge.native_inventory_view_requests()):
            work = self.service_inventory_view(active, requests=requests, visit=visit)
        else:
            return False
        request = asyncio.create_task(work)
        request.add_done_callback(lambda _: self.bridge.wake_guest_update())
        self.stock_inventory_job = visit, layout, request
        return layout

    async def service_inventory_view(self, active: bool, *, requests=None, visit=None) -> None:
        if requests is None:
            requests = self.bridge.native_inventory_view_requests()
        if not requests or not active or self.stopping or not self.host_session or not self.zone_epoch:
            return
        sequence, event, area, pawn = requests[-1]
        if (visit is not None and self.stock_interaction_scope() != visit
                or event != "open" or area != self.last_game.get("map")
                or pawn != self.last_game.get("pawns", {}).get("local", {}).get("name")):
            return
        operation = uuid.uuid5(self.bridge.input_namespace,
                               f"{self.host_session}:{self.zone_epoch}:{pawn}:inventory:{sequence}").hex
        try:
            if (not self.last_game.get("save_scope") or not native_guest_drop_record.supported_map(area)
                    or not all(self.gameplay.get(capability) == 1 for capability in (
                        native_guest_drop_record.CAPABILITY, native_inventory.STORE_CAPABILITY,
                        native_inventory.SORT_CAPABILITY, native_inventory.SPLIT_CAPABILITY))):
                raise ValueError("The host or guest stock inventory is not ready")
            grant_pending = (type(self.last_game.get(native_inventory_grant.READY)) is int
                             or self.guest_grants.request is not None)
            if grant_pending:
                self.guest_ui.queue_stock_inventory(self)
            elif (self.guest_ui.identity != (self.host_session, self.zone_epoch, area)
                  or self.guest_ui.digest == "-" or self.guest_ui.inventory_needs_refresh(self)):
                # A local grant may arrive while the new view is being read.
                await self.guest_ui.refresh(self, allow_local_pending=True)
            if visit is not None and self.stock_interaction_scope() != visit:
                return
            preview_mode = ()
            if self.gameplay.get(native_inventory.TAKE_AMMO_PREVIEW_CAPABILITY) == 1:
                preview_mode = ("2",)
            elif self.gameplay.get(native_inventory.SPLIT_PREVIEW_CAPABILITY) == 1:
                preview_mode = ("1",)
            snapshot = await self.bridge.command("native-inventory-stock-open", str(sequence), self.zone_epoch,
                                                 *preview_mode, timeout=5)
            proof = snapshot.get("native_inventory_view", {})
            if (proof.get("state"), proof.get("sequence"), proof.get("map"), proof.get("pawn")) != (
                "stock", sequence, area, pawn,
            ):
                raise RuntimeError("The native backpack did not verify its isolated view")
            native_guest_drop.install_stock_reply(self, snapshot, visit)
            if visit is None or self.stock_interaction_scope() == visit:
                self.control.event("native_stock_inventory_opened", operation_id=operation, **proof)
        except (KeyError, TypeError, OSError, RuntimeError, ValueError) as error:
            self.control.event("native_stock_inventory_unavailable", operation_id=operation, reason=str(error))
            if visit is None or self.stock_interaction_scope() == visit:
                with contextlib.suppress(OSError, RuntimeError, ValueError):
                    snapshot = await self.bridge.command("native-inventory-stock-unavailable", str(sequence), area, timeout=2)
                    native_guest_drop.install_stock_reply(self, snapshot, visit)

    async def renew_native_interactions(self) -> None:
        features = (
            (GUEST_INTERACTION_SHOP, self.invite.get("native_shop_view"),
             native_finite_shop.MERCHANTS, "native-shop-view-heartbeat"),
            (GUEST_INTERACTION_BROKER, self.invite.get("native_broker_input"),
             (native_broker.BLACK_MARKET,), "native-broker-input-heartbeat"),
            (GUEST_INTERACTION_DIALOGUE, self.dialogue_view is not None,
             self.dialogue_view.maps if self.dialogue_view else (), native_dialogue.HEARTBEAT),
            (GUEST_INTERACTION_MOSBY, self.mosby_station is not None,
             native_mosby_station_view.ORDINARY_MAPS, native_mosby_station_view.HEARTBEAT),
        )
        inbox = self.bridge.local_bridge
        memory = inbox is not None and inbox.guest_interaction_lease_available
        memory_armed = False
        file_leases = set()
        sequence, seen = None, 0.0
        try:
            while not self.stopping and self.bridge.process.poll() is None:
                game = self.bridge.snapshot()
                now = time.monotonic()
                if game and game.get("sequence") != sequence:
                    sequence, seen = game["sequence"], now
                area = game.get("map") if game else None
                pawn = game.get("pawns", {}).get("local", {}).get("name") if game else None
                active = (game and game.get("state") == "connected" and self.transport.connected
                          and self.host_session and not self.needs_travel and not self.server_transitioning
                          and now - seen < 1.5)
                stamp = int(time.time()) if active else 0
                enabled = [(bit, filename) for bit, supported, maps, filename in features
                           if active and supported and area in maps]
                if active and self.wire_board is not None and area in self.allowed_maps - PLAYTEST_MAPS:
                    with contextlib.suppress(OSError):
                        native_wire_board.renew(self.bridge, area, stamp)
                if memory:
                    was_armed = memory_armed
                    memory_armed = False
                    if (enabled and isinstance(pawn, str) and 0 < len(pawn) <= 512
                            and pawn.isascii() and pawn.isprintable()):
                        # Bind the lease to the sampled local pawn, so the old lease cannot arm its replacement.
                        memory_armed = inbox.publish_guest_interaction_lease(
                            stamp, sum(bit for bit, _ in enabled), area, pawn)
                    if was_armed and not memory_armed:
                        inbox.publish_guest_interaction_lease(0, 0)
                else:
                    current_files = {self.bridge.directory / filename for _, filename in enabled}
                    for path in file_leases - current_files:
                        with contextlib.suppress(OSError):
                            path.unlink(missing_ok=True)
                    for path in current_files:
                        with contextlib.suppress(OSError):
                            write_text(path, f"{stamp}\n")
                    file_leases = current_files
                if self.mindcore_view:
                    present = (native_mindcore_view.valid_pawn(pawn) and game.get("state") == "connected"
                               and game.get("map") == native_mindcore.MAP and now - seen < 1.5)
                    leases = ((1, native_mindcore_view.HEARTBEAT), (2, native_mosby_station_view.DOWNLOAD_HEARTBEAT))
                    for stage, filename in leases:
                        path = self.bridge.directory / filename
                        with contextlib.suppress(OSError):
                            if present and self.mindcore_stage_ready(stage) and (stage == 1 or self.mosby_station):
                                write_text(path, f"{int(time.time())}\t{pawn}\n")
                            else:
                                path.unlink(missing_ok=True)
                await asyncio.sleep(.4)
        finally:
            if memory_armed:
                inbox.publish_guest_interaction_lease(0, 0)
            for path in file_leases:
                with contextlib.suppress(OSError):
                    path.unlink(missing_ok=True)

    def mindcore_stage_ready(self, stage=1) -> bool:
        return (not self.stopping and self.transport.connected and self.transport.game_access
                and bool(self.host_session and self.zone_epoch) and self.expected_zone == native_mindcore.MAP
                and not self.needs_travel and not self.server_transitioning and time.monotonic() - self.gameplay_seen < 2
                and native_mindcore_view.qualified_stage(self.gameplay, stage)
                and (stage == 1 or self.gameplay.get("host_world", {}).get(native_mosby_station_view.DOWNLOAD_READY) is True))

    def gameplay_snapshot_ready(self) -> bool:
        return self.snapshot_request is not None and self.snapshot_request.done()

    def _active_gameplay_visit(self):
        if (not self.stopping and self.zone_epoch and not self.needs_travel and not self.server_transitioning
                and self.last_game.get("state") == "connected" and self.last_game.get("map") == self.expected_zone):
            return self.host_session, self.zone_epoch, self.expected_zone
        return None

    def _gameplay_change_deadline(self) -> float | None:
        if (self._active_gameplay_visit() and isinstance(self.transport, link.ClientLink)
                and self.transport.gameplay_changed(self.zone_epoch)):
            return self.last_snapshot_started + _GAMEPLAY_CHANGE_INTERVAL
        return None

    def gameplay_change_ready(self) -> bool:
        if self.snapshot_request is not None:
            return False
        deadline = self._gameplay_change_deadline()
        return deadline is not None and time.monotonic() >= deadline

    def _cancel_gameplay_change_wakeup(self) -> None:
        if self.gameplay_change_wakeup is not None:
            self.gameplay_change_wakeup.cancel()
            self.gameplay_change_wakeup = None

    def _wake_at_gameplay_change_deadline(self) -> None:
        self.gameplay_change_wakeup = None
        self.wake_for_gameplay_change()

    def wake_for_gameplay_change(self) -> None:
        deadline = self._gameplay_change_deadline()
        if deadline is None:
            return
        delay = deadline - time.monotonic()
        if delay <= 0:
            self._cancel_gameplay_change_wakeup()
            if self.snapshot_request is None:
                self.bridge.wake_guest_update()
        elif self.gameplay_change_wakeup is None:
            # Keep the snapshot interval even if the hint arrives before it.
            # Recheck the visit and request state at the deadline.
            self.gameplay_change_wakeup = asyncio.get_running_loop().call_later(
                delay, self._wake_at_gameplay_change_deadline)

    async def cancel_gameplay_snapshot(self) -> None:
        self._cancel_gameplay_change_wakeup()
        if self.snapshot_request is not None:
            pending, self.snapshot_request = self.snapshot_request, None
            pending.cancel()
            with contextlib.suppress(asyncio.CancelledError, OSError, RuntimeError):
                await pending

    async def clear_zone_loading(self) -> None:
        source_fade, self.source_fade = self.source_fade, None
        if destination := getattr(self, "loading_zone", None):
            self.loading_zone = None
            with contextlib.suppress(OSError, RuntimeError, ValueError):
                if getattr(self.bridge, "resident_guest_native_status", False) is True:
                    if source_fade:
                        await self._resident_guest_fade(source_fade[0], "-")
                else:
                    await self.bridge.command("native-zone-loading-clear", destination, timeout=2)

    def update_map_package_check(self, challenge) -> None:
        previous = self.map_package_check
        if not challenge or not self.dynamic_maps or self.needs_travel:
            if previous is not None:
                self.map_package_check = None
                previous[-1].cancel()
            return
        nonce, package = challenge
        visit = self.host_session, self.zone_epoch, self.expected_zone
        if previous is not None:
            if previous[:3] == (visit, nonce, package):
                return
            previous[-1].cancel()
        pending = asyncio.create_task(native_map_preflight.wait_for_package(self.bridge, package))
        self.map_package_check = visit, nonce, package, pending
        pending.add_done_callback(lambda _: self.bridge.wake_guest_update())

    def map_package_vote(self):
        if self.map_package_check is None or self.needs_travel:
            return None
        visit, nonce, package, pending = self.map_package_check
        if visit != (self.host_session, self.zone_epoch, self.expected_zone) or not pending.done() or pending.cancelled():
            return None
        installed = pending.result()
        if installed is None:
            return None
        if installed and package not in self.allowed_maps:
            self.allowed_maps |= {package}
        return visit[1], nonce, installed

    async def _resident_guest_fade(self, source_visit: tuple[str, str, str], destination: str) -> None:
        scope = self.invite["character_id"].replace("-", "")
        await self.bridge.command("native-resident-guest-fade", scope, *source_visit[:2], destination, timeout=2)

    async def start_guest_zone_loading(self, source_visit: tuple[str, str, str], destination: str) -> None:
        if self.loading_zone != destination:
            await self.clear_zone_loading()
        self.loading_zone = destination
        if getattr(self.bridge, "resident_guest_native_status", False) is True:
            try:
                await self._resident_guest_fade(source_visit, destination)
            except (OSError, RuntimeError, ValueError) as error:
                self.control.event("native_guest_travel_cover_unavailable", destination=destination, reason=str(error))
                return
        elif not await _start_zone_loading(self.bridge, self.control, destination, "guest", source=source_visit[2]):
            return
        self.source_fade = source_visit, destination, time.monotonic()

    async def sync_zone_loading(self, destination: object) -> None:
        state = self.last_game
        if (not self.host_session or not self.zone_epoch or self.needs_travel
                or state.get("map") != self.expected_zone
                or (state.get("state") != "connected"
                    and (state.get("mode"), state.get("state")) != ("client", "disconnected"))):
            return
        if not self.server_transitioning:
            await self.clear_zone_loading()
            return
        if (state.get("native_zone_loading_support") is not True
                or not isinstance(destination, str) or destination not in self.allowed_maps
                or destination == self.expected_zone):
            return
        visit = self.host_session, self.zone_epoch, self.expected_zone
        if not self.source_fade or self.source_fade[:2] != (visit, destination):
            await self.start_guest_zone_loading(visit, destination)

    def stock_transfers_pending(self, visit) -> bool:
        if self.last_game.get(NATIVE_RESIDENT_GUEST_STATUS) is not True:
            return False
        if not visit or self.bridge.resident_stock_transfers_pending():
            return True
        # A pickup received while a pawn was temporarily unbound can still
        # be waiting for the worker to observe the restored binding.
        binding = (*visit[:2], self.last_game.get("save_scope"), *visit[2:])
        if any(row[:5] == binding for queue in self.deferred_stock_pickups for _, row in queue):
            return True
        # Only the latest drop per stack is needed because it awaits all its
        # predecessors. Motion updates to items already dropped are independent.
        return any(scope == visit and not task.done()
                   for requests in (self.stock_pickup_requests, self.stock_drop_sources)
                   for (scope, _), task in requests.items())

    def acknowledge_departure_reports(self, active: bool) -> None:
        visit = self.stock_interaction_scope() if active and not self.suspended else None
        offer = self.departure_offer
        if (not offer or not visit or offer[0] != visit[1] or not self.transport.game_access
                or self.last_game.get("native_resident_consumable_waiting") is True
                or self.stock_transfers_pending(visit)
                or self.guest_personal_actions.pending or self.bridge.resident_personal_input_pending()
                or self.cooked_meals.pending or self.stock_inventory_job is not None
                or self.shop_view and self.shop_view.mutation_pending(self, visit)
                or self.resident_barter_view and self.resident_barter_view.mutation_pending(visit)
                or self.wire_board and self.wire_board.mutation_pending(visit)):
            self.departure_ready = None
            return
        self.departure_ready = offer
        self._schedule_gameplay_snapshot(edges_only=True)

    async def _request_gameplay_snapshot(self, request: dict, *, voice_report=None, notice=None,
                                         stock_connection=None) -> tuple[dict, float]:
        binding = self.stock_interaction_scope(), self.last_game.get("save_scope")
        if stock_connection is None:
            stock_connection = self.stock_join_generation
        elif stock_connection != self.stock_join_generation:
            request.pop(resident_avatar.REPORT, None)
        if voice_report is not None and voice_report[0] != binding:
            request.pop(native_voice.REPORT)
            voice_report = None
        try:
            reply = await self.transport.request(request, timeout=2)
            if (notice is not None and notice[0] == self._active_gameplay_visit()
                    and reply.get("ok") is False and reply.get("error") == "native_actions_busy"):
                self.transport.retry_busy_gameplay_change(notice[1])
            row = request.get(resident_avatar.REPORT)
            avatar_ack = reply.get(resident_avatar.ACK) if stock_connection == self.stock_join_generation else None
            voice_ack = reply.get(native_voice.ACK)
            if ((type(avatar_ack) is int or type(voice_ack) is int)
                    and reply.get("ok") is True and reply.get("zone_epoch") == self.zone_epoch
                    and binding[0] is not None and binding ==
                    (self.stock_interaction_scope(), self.last_game.get("save_scope"))):
                if type(avatar_ack) is int and avatar_ack == resident_avatar.REQUEST_LOOK and row is None:
                    self.last_avatar_sent = None
                elif (type(avatar_ack) is int and row is not None and request.get("zone_epoch") == self.zone_epoch
                      and avatar_ack == resident_avatar.decode_row(row)[1]):
                    self.last_avatar_sent = self.zone_epoch, row
                if (type(voice_ack) is int and voice_report == (binding, voice_ack)
                        and reply.get("zone") == binding[0][2] and not reply.get("travel_in_progress")):
                    self.last_voice_ack = voice_report
            return reply, time.monotonic()
        finally:
            self.bridge.wake_guest_update()

    def _last_utility_edge(self, field):
        edge = self.last_utility_edges.get(field)
        if edge is not None and edge[0] == self.zone_epoch:
            return edge

    def _due_travel_report(self, field, report, now):
        prior = self.travel_report_attempts.get(field)
        if (report is not None and report[0] == self.zone_epoch
                and (prior is None or report != prior[0] or now >= prior[1])):
            return report

    def _schedule_gameplay_snapshot(self, *, edges_only: bool = False) -> None:
        if self.snapshot_request is not None or self.stopping:
            return
        now = time.monotonic()
        active_visit = self._active_gameplay_visit()
        active = active_visit is not None
        sprint = self.last_game.get("player_local_sprint") if active else None
        aim = self.last_game.get(native_player_avatar.LOCAL_AIM) if active else None
        sprint_update = (self.zone_epoch, sprint) if type(sprint) is bool else None
        aim_update = (self.zone_epoch, aim) if type(aim) is bool else None
        utility_updates = {}
        if active and self.gameplay.get(native_flashlight.GUEST_SUPPORT) is True:
            flashlight = native_flashlight.guest_update(self.last_game, self.zone_epoch)
            utility_updates[native_flashlight.GUEST_SOURCE] = (
                native_flashlight.guest_edge(flashlight), flashlight[1] if flashlight else None)
        outfit_frame = self.gameplay.get(native_player_avatar.KEY)
        if active and isinstance(outfit_frame, dict):
            for support, field, local in (("lighter_modes", native_player_avatar.GUEST_LIGHTER, native_player_avatar.LOCAL_LIGHTER),
                                          ("visor_players", native_player_avatar.GUEST_VISOR, native_player_avatar.LOCAL_VISOR)):
                if support in outfit_frame:
                    value = self.last_game.get(local)
                    utility_updates[field] = ((self.zone_epoch, value), value) if value is not None else (None, "-")
        utility_edges = {field for field, (edge, _) in utility_updates.items()
                         if edge != self._last_utility_edge(field)}
        sprint_changed = sprint_update is not None and sprint_update != self.last_sprint_sent
        aim_changed = aim_update is not None and aim_update != self.last_aim_sent
        # A busy reply can leave the same offer pending. Pace its retry without
        # delaying a new vote, a new departure, or other immediate input edges.
        voting = self._due_travel_report(native_map_preflight.VOTE, self.map_package_vote(), now)
        departure = self._due_travel_report(_DEPARTURE_READY, self.departure_ready, now) if (
            active and self.departure_ready == self.departure_offer) else None
        if departure and self.stock_transfers_pending(self.stock_interaction_scope()):
            self.departure_ready = departure = None
        events = native_voice.client_events(self.last_game) if active else []
        resident = self.last_game.get(NATIVE_RESIDENT_GUEST_STATUS) is True
        voice_report = None
        if resident and events and (scope := self.stock_interaction_scope()):
            voice_report = (scope, self.last_game.get("save_scope")), max(event for event, _ in events)
        voice_pending = voice_report is not None and voice_report != self.last_voice_ack
        voice_changed = voice_pending and voice_report != self.last_voice_attempt
        avatar = None
        if (resident and active and self.last_game.get(resident_avatar.LOCAL) and now >= self.next_avatar_attempt
                and (avatar_scope := self.stock_interaction_scope())):
            avatar = resident_avatar.local_row(self.last_game, guest_scope=avatar_scope)
            if (self.zone_epoch, avatar) == self.last_avatar_sent:
                avatar = None
        trigger = "periodic"
        if edges_only or now < self.next_snapshot:
            early_sprint = sprint_changed and not self.avatar_motion_coverage.active(self, now)
            if (early_sprint or aim_changed or utility_edges or voting
                    or voice_changed or avatar or departure):
                trigger = "local_update"
            elif self.gameplay_change_ready():
                trigger = "host_hint"
            else:
                return
        notice = None
        if active and isinstance(self.transport, link.ClientLink) and self.transport.gameplay_changed(self.zone_epoch):
            if receipt := self.transport.consume_gameplay_change():
                notice = active_visit, receipt
        self._cancel_gameplay_change_wakeup()
        self.last_snapshot_started = now
        self.next_snapshot = now + 0.5
        base = self.gameplay_snapshots.base
        request = {"action": "snapshot", gameplay_snapshot.BASE: base or ""}
        if voting:
            request.update({"zone_epoch": voting[0], native_map_preflight.VOTE: [voting[1], voting[2]]})
            self.travel_report_attempts[native_map_preflight.VOTE] = voting, now + _TRAVEL_REPORT_RETRY
        if departure:
            request.update({"zone_epoch": departure[0], _DEPARTURE_READY: departure[1]})
            self.travel_report_attempts[_DEPARTURE_READY] = departure, now + _TRAVEL_REPORT_RETRY
        if not base:
            # Let the first full reply supply an acknowledged base and advertise
            # the delta formats the host can actually send.
            request[gameplay_snapshot.FIELD_UPDATES] = gameplay_snapshot.DEVICE_STATE_LEVEL
        else:
            if self.gameplay_snapshots.compact_deltas:
                request[gameplay_snapshot.FIELD_UPDATES] = (gameplay_snapshot.DEVICE_STATE_LEVEL
                    if self.gameplay_snapshots.device_state_updates else gameplay_snapshot.CRATE_ITEM_LEVEL
                    if self.gameplay_snapshots.crate_item_updates else gameplay_snapshot.PLACED_PICKUP_LEVEL
                    if self.gameplay_snapshots.placed_pickup_updates else gameplay_snapshot.HEALTH_SEQUENCE_LEVEL
                    if self.gameplay_snapshots.health_sequence_updates else gameplay_snapshot.ROSTER_LEVEL
                    if self.gameplay_snapshots.roster_updates else gameplay_snapshot.JOURNAL_ROW_LEVEL
                    if self.gameplay_snapshots.journal_row_updates else gameplay_snapshot.COMPACT_DELTA_LEVEL)
            else:
                if self.gameplay_snapshots.row_updates:
                    request[gameplay_snapshot.ROW_UPDATES] = True
                if self.gameplay_snapshots.world_updates:
                    request[gameplay_snapshot.WORLD_UPDATES] = True
                if self.gameplay_snapshots.placement_updates:
                    request[gameplay_snapshot.PLACEMENT_UPDATES] = True
                if self.gameplay_snapshots.drop_updates:
                    request[gameplay_snapshot.DROP_UPDATES] = True
                if self.gameplay_snapshots.field_updates:
                    request[gameplay_snapshot.FIELD_UPDATES] = (
                        gameplay_snapshot.SCENE_FIELD_LEVEL if self.gameplay_snapshots.scene_field_updates else True
                    )
        if active:
            if events and (not resident or voice_pending):
                request.update({native_voice.REPORT: events, "zone_epoch": self.zone_epoch})
                self.last_voice_attempt = voice_report
            if avatar:
                request.update({resident_avatar.REPORT: avatar, "zone_epoch": self.zone_epoch})
                self.next_avatar_attempt = now + .25
            if package_ack := self.resident_package_delivery.acknowledge(self):
                request.update({native_package_handoff_journal.ACK: package_ack, "zone_epoch": self.zone_epoch})
            if board_ack := self.board_inventory.acknowledge():
                request.update({native_board_contract.INVENTORY_ACK: board_ack, "zone_epoch": self.zone_epoch})
            if aim_update is not None:
                request.update(avatar_aim=aim, zone_epoch=self.zone_epoch)
            if sprint_update is not None:
                request.update(sprinting=sprint, zone_epoch=self.zone_epoch)
            for field, (edge, value) in utility_updates.items():
                if edge is not None:
                    self.last_utility_edges[field] = edge
                    self.utility_clear_deadlines.pop(field, None)
                elif field in utility_edges:
                    # The first clear can be lost or arrive before the host has a current
                    # pawn. Repeat on normal snapshots until the old state would expire.
                    self.last_utility_edges.pop(field, None)
                    self.utility_clear_deadlines[field] = self.zone_epoch, now + native_player_avatar.UTILITY_LEASE_SECONDS
                visit, deadline = self.utility_clear_deadlines.get(field, (None, 0.0))
                if edge is not None or (visit == self.zone_epoch and now < deadline):
                    request.update({field: value, "zone_epoch": self.zone_epoch})
                else:
                    self.utility_clear_deadlines.pop(field, None)
        self.last_sprint_sent, self.last_aim_sent = sprint_update, aim_update
        self.snapshot_request = asyncio.create_task(
            self._request_gameplay_snapshot(request, voice_report=voice_report if voice_pending else None,
                                            notice=notice, stock_connection=self.stock_join_generation))
        if capture := interaction_timing.active.get():
            capture.snapshot_started(trigger)

    async def refresh_gameplay(self, *, project: bool = True, wait: bool = True, force: bool = False) -> None:
        if self.check_host_end():
            return
        if force and self.snapshot_request is None:
            self.next_snapshot = 0.0
        self._schedule_gameplay_snapshot()
        pending = self.snapshot_request
        if pending is not None and (wait or pending.done()):
            try:
                try:
                    reply, received_at = await pending
                except asyncio.CancelledError:
                    if self.snapshot_request is not pending:
                        return
                    raise
                if self.snapshot_request is not pending:
                    return
                self.snapshot_request = None
                if reply.get("ok") is True:
                    area, epoch = reply.get("zone"), reply.get("zone_epoch")
                    transitioning = reply.get("travel_in_progress", False)
                    if (not isinstance(area, str) or not area or not isinstance(epoch, str) or not epoch
                            or type(transitioning) is not bool
                            or (epoch == self.zone_epoch and self.expected_zone and area != self.expected_zone)):
                        self.gameplay_snapshots.clear()
                        raise link.LinkError("invalid_gameplay_snapshot_visit")
                    projection_only = (native_resident_placed_pickup.FRAME,)
                    if self.last_game.get(NATIVE_RESIDENT_GUEST_STATUS) is True:
                        projection_only += (native_loose_pickup.QUEST_FRAME,)
                    gameplay = self.gameplay_snapshots.read(reply, projection_only=projection_only)
                    self.stock_door_view.reconcile(gameplay, area, epoch)
                    self.stock_switch_view.reconcile(gameplay, area, epoch)
                    self.stock_switch_view.note_media_clock(reply, received_at)
                    visit = self.host_session, epoch, area
                    self.loose_pickup_view.reconcile(gameplay, visit)
                    self.crate_roll_view.reconcile(gameplay, visit)
                    self.gameplay = gameplay
                    if isinstance(self.transport, link.ClientLink):
                        self.transport.acknowledge_gameplay_snapshot(reply)
                    viewer = reply.get("viewer_role")
                    if viewer in ("guest", "guest2", "guest3", "guest4"):
                        self.viewer_role = viewer
                    self.gameplay_seen = received_at
                    self.server_transitioning = transitioning
                    reservation = reply.get("native_return_reservation")
                    self.native_return_reservation = reservation if type(reservation) is int else None
                    self.native_return_retry_allowed = reply.get("native_return_retry_allowed") is True
                    if self.zone_epoch and epoch != self.zone_epoch:
                        self.needs_travel = True
                        self.loot_tracking = None
                        self.empty_zone_retry.note_transition(self.host_session, epoch, area)
                        self.control.event("zone_rejoin_requested", zone_epoch=epoch)
                    self.zone_epoch = epoch
                    nonce = reply.get(_DEPARTURE_OFFER)
                    self.departure_offer = (epoch, nonce) if (
                        not self.server_transitioning and isinstance(nonce, str) and party.REQUEST_ID.fullmatch(nonce)
                    ) else None
                    if self.departure_ready != self.departure_offer:
                        self.departure_ready = None
                    self.expected_zone = area
                    self.zone_fade_from = reply.get("zone_fade_from")
                    self.update_map_package_check(native_map_preflight.challenge(reply.get(native_map_preflight.CHALLENGE)))
                    await self.sync_zone_loading(reply.get("loading_zone"))
                    # Send the latest edges after handoff without waiting for
                    # another idle iteration or blocking the input loop.
                    self._schedule_gameplay_snapshot(edges_only=True)
            except (OSError, RuntimeError) as error:
                fields = {"error_type": type(error).__name__}
                if isinstance(error, link.LinkError):
                    fields["reason"] = str(error)
                self.control.event("gameplay_snapshot_unavailable", **fields)
            finally:
                if self.snapshot_request is pending:
                    self.snapshot_request = None
        if project:
            await self.project_gameplay()

    async def project_resident_stock_doors(self, frame, visit, *, immediate=False) -> None:
        game = self.last_game
        if (not frame or visit is None or self.stock_interaction_scope() != visit
                or game.get(NATIVE_RESIDENT_GUEST_STATUS) is not True):
            return
        session, epoch, _, pawn = visit
        try:
            projected = await native_stock_door.project(
                self.bridge, game, frame, epoch, resident_visit=(session, epoch, game.get("save_scope"), pawn),
                resident_view=self.stock_door_view, immediate=immediate,
            )
        except (OSError, RuntimeError, ValueError) as error:
            if self.stock_interaction_scope() == visit:
                self.next_resident_door_projection = time.monotonic() + 0.5
                self.control.event("native_stock_door_projection_deferred", reason=str(error))
        else:
            if self.last_game is game and self.stock_interaction_scope() == visit:
                self.last_game = projected

    def placed_pickup_frame(self):
        section = native_resident_placed_pickup.FRAME
        return self.gameplay_snapshots.read_only_section(section, self.gameplay.get(section))

    def authored_quest_frame(self):
        section = native_loose_pickup.QUEST_FRAME
        return self.gameplay_snapshots.read_only_section(section, self.gameplay.get(section))

    async def project_gameplay(self) -> None:
        now = time.monotonic()
        resident = self.last_game.get(NATIVE_RESIDENT_GUEST_STATUS) is True
        if resident:
            wipe_capable = self.last_game.get(native_resident_wipe.CAPABILITY)
            if wipe_capable:
                await self.resident_wipe.sync(self)
            if self.last_game.get(native_resident_party.GUEST_ROW):
                if not wipe_capable or not self.resident_wipe.blocks_projection(self):
                    await self.resident_party.project(self)
                await self.resident_party.observe_casualties(self)
                await self.resident_party.presses(
                    self, self.bridge.resident_party_presses, retryable=_STOCK_REVIVE_RETRY_REASONS)
            visit = self.stock_interaction_scope()
            if placed := self.placed_pickup_frame():
                await self.resident_placed_pickup_view.project(self, placed)
            if placement := self.gameplay.get(native_dead_drop.FRAME):
                await self.resident_placed_pickup_view.project_quest(self, placement, visit)
            if (placements := self.authored_quest_frame()) is not None:
                await self.resident_placed_pickup_view.project_authored_quests(
                    self, placements, visit, read_frame=self.authored_quest_frame)
            if walls := self.gameplay.get(native_exit_walls.KEY):
                await self.exit_wall_view.project(self, walls, visit)
            if acid := self.gameplay.get(native_anomaly_effects.ACID_POOLS):
                await self.acid_pool_playback.project_resident(self, acid, visit)
            if fixed := self.gameplay.get(native_anomaly_effects.FIXED_EXPLOSIVES):
                await self.fixed_explosive_playback.project_resident(self, fixed, visit)
            if ground_fire := self.gameplay.get(native_drum_fire.KEY):
                await self.drum_fire_playback.project(self, ground_fire, visit)
            if mobile := self.gameplay.get(native_anomaly_effects.MOBILE_CANISTERS):
                await self.mobile_canister_playback.project_resident(self, mobile, visit)
            anomaly_cues = self.gameplay.get(native_anomaly_effects.KEY)
            if anomaly_cues or self.stock_explosion_playback.pending or self.stock_explosion_playback.task is not None:
                await self.stock_explosion_playback.project(self, anomaly_cues, visit)
            if electrodes := self.gameplay.get(native_anomaly_effects.ELECTRODE_ROSTER):
                await self.electrode_playback.project(self, electrodes, visit)
            if jammer := self.gameplay.get(native_flood_jammer.RESIDENT_STATE):
                await self.jammer_playback.project(self, jammer, visit)
            if angler := self.gameplay.get(native_anomaly_effects.ANGLER_COLORS):
                await self.angler_playback.project(self, angler, visit)
            if rubble := self.gameplay.get(native_destructibles.KEY):
                try:
                    await self.destructible_playback.project_resident(
                        self, rubble, visit, overflow=self.gameplay.get(native_destructibles.OVERFLOW_KEY))
                except (OSError, RuntimeError, ValueError) as error:
                    if self.stock_interaction_scope() == visit:
                        self.control.event("native_destructible_projection_deferred", reason=str(error))
            if now >= self.next_resident_door_projection:
                await self.project_resident_stock_doors(self.gameplay.get(native_stock_door.KEY), visit)
            if (unlocked := self.gameplay.get(native_loot.CRATE_UNLOCKS)) or self.crate_unlock_view.applied:
                await self.crate_unlock_view.project(self, unlocked, visit)
            switches = self.gameplay.get(native_stock_switch.KEY)
            if (switches and visit is not None and self.stock_interaction_scope() == visit
                    and now >= self.next_resident_switch_projection):
                try:
                    self.last_game = await self.stock_switch_view.project_resident(self, switches)
                except (OSError, RuntimeError, ValueError) as error:
                    if self.stock_interaction_scope() == visit:
                        self.next_resident_switch_projection = time.monotonic() + 0.5
                        self.control.event("native_stock_switch_projection_deferred", reason=str(error))
            host_world = self.gameplay.get("host_world", {})
            local_world_view = self.last_game.get(native_weather_view.LOCAL_CAPABILITY) is True
            view_idle = self.resident_world_view_job is None or self.resident_world_view_job[1].done()
            if (view_idle and host_world.get("native_world_view") and visit is not None
                    and self.stock_interaction_scope() == visit and now >= self.next_resident_weather_projection):
                try:
                    if local_world_view:
                        await self.project_weather(host_world, apply_view=False)
                    else:
                        await self.project_weather(host_world)
                except (OSError, RuntimeError, ValueError) as error:
                    if self.stock_interaction_scope() == visit:
                        self.next_resident_weather_projection = time.monotonic() + 0.5
                        self.control.event("native_weather_projection_deferred", reason=str(error))
            # A completed world update can supply the stock cue bindings. Let
            # those cues finish before queueing another periodic world update.
            await self.poll_resident_world_view(visit if local_world_view else None)
            if visit is not None and self.stock_interaction_scope() == visit and time.monotonic() - self.gameplay_seen < 3:
                if self.guest_clock:
                    try:
                        await self.guest_clock.sync(self, resident=True)
                    except LocalCommandDeferred:
                        pass
                    except (OSError, RuntimeError, ValueError) as error:
                        self.guest_clock.next_refresh = time.monotonic() + 2
                        self.control.event("native_guest_clock_projection_deferred", reason=str(error))
                self.resident_audio.poll(self, self.bridge,
                    self.gameplay.get(native_pickup_audio.KEY), self.gameplay.get(native_voice.KEY))
                if self.stock_interaction_scope() == visit:
                    await self.resident_avatar_view.sync(self.bridge, self.last_game, visit[0], visit[1],
                        resident_avatar.guest_rows(self.gameplay.get(resident_avatar.FRAME), visit[2], visit[1]),
                        party_hud.read_members(self.gameplay.get(party_hud.KEY), visit[2], visit[1]))
            return

        if (now >= self.next_projection and not self.needs_travel and not self.server_transitioning
                and self.last_game.get("state") == "connected"):
            try:
                loot = self.gameplay.get("loot")
                if loot and loot["map"] == self.last_game.get("map"):
                    tracking = (loot["id"], *loot["position"], loot["map"])
                    if tracking != self.loot_tracking:
                        await self.bridge.command("loot-track", loot["id"],
                                                  *(str(axis) for axis in loot["position"]), timeout=3)
                        self.loot_tracking = tracking
                await project_players(self.bridge, self.last_game, self.gameplay, client=True, viewer_role=self.viewer_role)
                await self.downed_markers.sync(self)
                await native_dead_drop.project_client(self)
                if time.monotonic() - self.gameplay_seen < 3:
                    self.last_game = await self.voice_playback.sync(
                        self.bridge, self.control, self.last_game, self.gameplay.get(native_voice.KEY), self.zone_epoch)
                    self.last_game = await self.anomaly_playback.sync(
                        self.bridge, self.control, self.last_game, self.gameplay.get(native_anomaly_effects.KEY),
                        self.zone_epoch, self.host_session)
                    self.last_game = await native_anomaly_effects.project_sensors(
                        self.bridge, self.last_game, self.gameplay.get(native_anomaly_effects.VORTEX_SENSORS), self.zone_epoch)
                    self.last_game = await native_anomaly_effects.project_electrodes(
                        self.bridge, self.last_game, self.gameplay.get(native_anomaly_effects.ELECTRODE_PHASES), self.zone_epoch)
                    self.last_game = await native_anomaly_effects.project_angler_colors(
                        self.bridge, self.last_game, self.gameplay.get(native_anomaly_effects.ANGLER_COLORS), self.zone_epoch)
                    self.last_game = await native_anomaly_effects.project_observer_opacity(
                        self.bridge, self.last_game, self.gameplay.get(native_anomaly_effects.OBSERVER_OPACITY), self.zone_epoch)
                    self.last_game = await native_drum_fire.project(
                        self.bridge, self.last_game, self.gameplay.get(native_drum_fire.KEY), self.zone_epoch)
                    self.last_game = await native_anomaly_effects.project_canisters(
                        self.bridge, self.last_game, self.gameplay.get(native_anomaly_effects.CANISTERS), self.zone_epoch)
                    self.last_game = await native_anomaly_effects.project_fixed_explosives(
                        self.bridge, self.last_game, self.gameplay.get(native_anomaly_effects.FIXED_EXPLOSIVES), self.zone_epoch)
                    self.last_game = await self.destructible_playback.project(
                        self.bridge, self.last_game, self.gameplay.get(native_destructibles.KEY), self.zone_epoch)
                    self.last_game = await self.acid_pool_playback.project(
                        self.bridge, self.last_game, self.gameplay.get(native_anomaly_effects.ACID_POOLS), self.zone_epoch)
                    self.last_game = await self.pickup_playback.sync(
                        self.bridge, self.control, self.last_game, self.gameplay.get(native_pickup_audio.KEY),
                        self.zone_epoch, self.host_session)
                    self.last_game = await native_player_avatar.project(
                        self.bridge, self.last_game, self.gameplay.get(native_player_avatar.KEY), self.zone_epoch)
                    self.last_game = await native_stock_door.project(
                        self.bridge, self.last_game, self.gameplay.get(native_stock_door.KEY), self.zone_epoch)
                    self.last_game = await native_stock_switch.project(
                        self.bridge, self.last_game, self.gameplay.get(native_stock_switch.KEY), self.zone_epoch)
                    self.last_game = await native_stock_enemy_drops.project_broker_cue(
                        self.bridge, self.last_game, self.gameplay.get(native_stock_enemy_drops.BROKER_CUE), self.zone_epoch)
                    await native_inventory_death.project_bags(self, self.bridge, self.invite["character_id"],
                                                               self.gameplay.get("native_backpacks", {}))
                    await native_authored_pickup.project(
                        self, self.bridge, self.gameplay.get(native_authored_pickup.STATE_KEY, {}),
                        gold_bag=self.gameplay.get(native_authored_pickup.GOLD_BAG_VIEW))
                    await self.loose_pickup_view.project(self, self.bridge, self.gameplay.get(native_loose_pickup.STATE))
                    await self.quest_placement_view.project(self)
                    await native_dust_cabinet.project_client(self)
                    await native_savlo_locker.project_client(self)
                    await native_flood_jammer.project_client(self)
                    await native_subway_valve.project_client(self)
                    await native_enemy_loot.project_client(self)
                    if self.invite.get("native_loot_input"):
                        locks = self.gameplay.get(native_loot.VEHICLE_LOCKS)
                        if self.pending_lockpick_unlocks and isinstance(locks, dict):
                            pending_unlocks = set(self.pending_lockpick_unlocks.values())
                            locks = {crate: locked for crate, locked in locks.items() if crate not in pending_unlocks}
                        self.last_game = await native_loot.project_vehicle_locks(
                            self.bridge, self.last_game, locks)
                        self.last_game = await native_loot.project_stock_alarms(
                            self.bridge, self.last_game, self.gameplay.get(native_loot.STOCK_ALARMS))
                        self.last_game = await native_loot.project_power_boxes(
                            self.bridge, self.last_game, self.gameplay.get(native_loot.POWER_BOX_STATES))
                await self.project_weather(self.gameplay.get("host_world", {}))
                if self.guest_clock:
                    await self.guest_clock.sync(self)
            except (OSError, RuntimeError) as error:
                self.next_projection = time.monotonic() + 2
                self.control.event("gameplay_projection_error", reason=str(error))
        if self.bridge.local_bridge is None and self.invite.get("native_loot_input"):
            await self.crate_lids.sync(self)

    async def cancel_resident_world_view(self) -> None:
        pending, self.resident_world_view_job = self.resident_world_view_job, None
        if pending is not None:
            task = pending[1]
            task.cancel()
            with contextlib.suppress(asyncio.CancelledError):
                await task

    async def poll_resident_world_view(self, scope) -> None:
        save = self.last_game.get("save_scope")
        binding = (scope, save) if scope is not None and save is not None else None
        if self.resident_world_view_job is not None:
            running, task = self.resident_world_view_job
            if running != binding:
                await self.cancel_resident_world_view()
            elif task.done():
                self.resident_world_view_job = None
                await task
            else:
                return
        if (binding is None or self.stock_interaction_scope() != scope
                or time.monotonic() < self.next_resident_weather_projection
                or self.pending_world_view(scope) is None):
            return
        self.resident_world_view_job = binding, asyncio.create_task(self.project_resident_world_view(*binding))

    async def project_resident_world_view(self, scope, save) -> None:
        if (self.stock_interaction_scope() != scope or self.last_game.get("save_scope") != save
                or self.last_game.get(native_weather_view.LOCAL_CAPABILITY) is not True):
            return
        try:
            await self.project_world_view(resident_save=save)
        except (OSError, RuntimeError, ValueError) as error:
            if self.stock_interaction_scope() == scope and self.last_game.get("save_scope") == save:
                self.next_resident_weather_projection = time.monotonic() + 0.5
                self.control.event("native_weather_projection_deferred", reason=str(error))

    async def project_weather(self, world, *, apply_view=True) -> None:
        scope = self.stock_interaction_scope()
        if scope is None:
            return
        if apply_view:
            await self.project_world_view()
        if self.stock_interaction_scope() != scope:
            return
        lightning = await self.weather_lightning.sync(
            self.bridge, self.control, self.last_game, world.get(native_weather_view.LIGHTNING), self.zone_epoch,
            snapshot_age=time.monotonic() - self.gameplay_seen,
        )
        if self.stock_interaction_scope() != scope:
            return
        self.last_game = lightning
        ambience = await self.storm_ambience.sync(
            self.bridge, self.control, self.last_game, world.get(native_storm_ambience.KEY), self.zone_epoch,
            time.monotonic() - self.gameplay_seen,
        )
        if self.stock_interaction_scope() != scope:
            return
        self.last_game = ambience
        sirens = await self.weather_sirens.sync(
            self.bridge, self.control, self.last_game, world.get(native_weather_view.KEY), self.zone_epoch,
            snapshot_age=time.monotonic() - self.gameplay_seen,
        )
        if self.stock_interaction_scope() == scope:
            self.last_game = sirens

    def pending_world_view(self, scope):
        if time.monotonic() - self.gameplay_seen >= 2:
            return None
        frame = self.gameplay.get("host_world", {}).get("native_world_view")
        if not isinstance(frame, dict) or frame.get("map") != scope[2] or frame.get("mode") != "sample":
            return None
        sequence = frame.get("sequence")
        if (type(sequence) is not int or not 0 < sequence < 2**53
                or self.world_view_cursor and self.world_view_cursor[0] == scope and self.world_view_cursor[1] >= sequence):
            return None
        return frame

    async def project_world_view(self, *, resident_save=None) -> None:
        scope = self.stock_interaction_scope()
        if scope is None or (frame := self.pending_world_view(scope)) is None:
            return
        _, epoch, area, _ = scope
        expected_actor = frame.get("actor")
        native_apply = self.last_game.get(native_weather_view.LOCAL_CAPABILITY) is True
        discovered = expected_actor != WORLD_VIEW_ACTORS.get(area)
        if (not native_weather_view.valid_day_actor(area, expected_actor)
                or (discovered and not native_apply)):
            return
        sequence = frame["sequence"]
        prior = self.last_game.get("native_world_view", {})
        same_view = (prior.get("map"), prior.get("actor"), prior.get("epoch")) == (area, expected_actor, epoch)
        if same_view and prior.get("sequence", 0) >= sequence:
            self.world_view_cursor = scope, prior["sequence"]
            return

        def current_binding():
            return (self.stock_interaction_scope() == scope
                    and (resident_save is None or self.last_game.get("save_scope") == resident_save))

        keys = ("game_seconds", "pitch", "yaw", "roll", "sun_x", "sun_y", "sun_z", "sun_intensity")
        numeric = [frame.get(key) for key in keys]
        sky = [frame.get(key) for key in ("sky_r", "sky_g", "sky_b")]
        weather = [frame.get(key) for key in WORLD_WEATHER_FIELDS]
        fog, cloud = weather[:2], weather[2:]
        fog_present = any(value is not None for value in fog)
        cloud_present = any(value is not None for value in cloud)
        weather_present = fog_present or cloud_present
        rain = [frame.get(key) for key in native_weather_view.RAIN_FIELDS]
        if (not all(type(value) in (int, float) and abs(value) < 10**12 for value in numeric)
                or (any(value is not None for value in sky) and not all(
                    type(value) in (int, float) and abs(value) <= 1.01 for value in sky))
                or (fog_present and not all(type(value) in (int, float) and low <= value <= high
                                             for value, (low, high) in zip(fog, ((0, 1.2001), (0, 2)))))
                or (cloud_present and not all(type(value) in (int, float) and low <= value <= high
                                               for value, (low, high) in zip(cloud, ((1, 10), (3, 20), (0, 1)))))
                or (not native_apply and fog_present != cloud_present)
                or any(value is not None for value in rain) and not native_weather_view.valid_rain(rain)
                or type(frame.get("sun_visible")) is not bool):
            return
        rain_present = native_weather_view.valid_rain(rain)
        weather_args = tuple("-" if value is None else str(value) for value in weather) if weather_present or rain_present else ()
        rain_args = tuple(map(str, rain)) if rain_present else ()
        action = (native_weather_view.LOCAL_APPLY if native_apply
                  else "native-world-view-apply")
        # Reserve half of the three-second visual lease to renew even
        # under sustained input. The first sample in a visit also waits its turn.
        replaceable = (action == native_weather_view.LOCAL_APPLY and same_view and prior.get("mode") == "applied"
                       and self.world_view_cursor
                       and self.world_view_cursor[0] == scope and time.monotonic() - self.world_view_projected_at < 1.5)
        scheduling = {"skip_if_busy": True} if replaceable else {}
        try:
            snapshot = await self.bridge.command(
                action, epoch, str(sequence), area, expected_actor,
                *(str(value) for value in numeric[:-1]), "1" if frame["sun_visible"] else "0", str(numeric[-1]),
                *("-" if value is None else str(value) for value in sky), *weather_args, *rain_args, timeout=3, **scheduling,
            )
        except LocalCommandDeferred:
            # The next projection pass can use the latest host sample.
            return
        except RuntimeError as error:
            unavailable = native_apply and str(error) in (native_weather_view.DAY_UNAVAILABLE,
                                                           native_weather_view.COMPONENTS_UNAVAILABLE)
            if str(error) != native_weather_view.ALREADY_OBSERVED and not unavailable:
                raise
            if current_binding():
                # A streamed controller or its scene may still be loading.
                # An expired lease may also leave a sample we've already seen.
                self.world_view_cursor = scope, sequence
            return
        if not current_binding():
            return
        proof = snapshot.get("native_world_view", {})
        weather_verified = proof.get("weather_verified") is True and all(
            type(proof.get(key)) in (int, float) for key, value in zip(WORLD_WEATHER_FIELDS, weather)
            if value is not None)
        rain_skipped = (rain_present and rain[0] > 0 and proof.get("rain_verified") is False
                        and proof.get("rain_skipped_nullrhi") is True)
        if (proof.get("map") != area or proof.get("actor") != expected_actor
                or proof.get("mode") != "applied" or proof.get("epoch") != epoch
                or proof.get("sequence") != sequence or proof.get("save_unchanged") is not True
                or weather_present and not weather_verified
                or rain_present and not (proof.get("rain_verified") is True or rain_skipped)):
            raise RuntimeError("The connected guest did not verify the host's rendered world frame")
        if "native_world_view_local_scope" in snapshot:
            sequence_at_reply, reply_pawn = snapshot["native_world_view_local_scope"]
            if reply_pawn != scope[3]:
                raise RuntimeError("The resident world view receipt did not match the current guest")
            # Another gameplay pass may already have read a newer native frame.
            # Its other state stays current and the verified weather is in the engine.
            if self.last_game.get("sequence", 0) <= sequence_at_reply:
                self.last_game = self.bridge.remember_local_world_view(self.last_game, snapshot)
        elif resident_save is None:
            self.last_game = snapshot
        else:
            raise RuntimeError("The resident world view receipt did not identify its local pawn")
        self.world_view_cursor = scope, sequence
        self.world_view_projected_at = time.monotonic()

    async def service_requests(self) -> None:
        for path, request in self.control.requests():
            action = request.get("action")
            try:
                if action == "drop-link":
                    self.suspended = True
                    await self.cancel_stock_inventory()
                    await self.cancel_gameplay_snapshot()
                    await self.transport.disconnect()
                    result = {"link_connected": False}
                elif action == "reconnect":
                    self.suspended = False
                    data = await self.recover()
                    result = {"link_connected": True, "resumed": data.get("resumed", False),
                              "game_connected": self.last_game.get("state") == "connected"}
                elif action == "walk":
                    await self.bridge.walk(request.get("x"), request.get("y"), request.get("milliseconds"),
                                           continuous=request.get("continuous", False))
                    result = {"movement_scheduled": True}
                elif action == "native-transport-probe" and self.last_game.get("native_transport", {}).get("state") == "ready":
                    result = await probe_transport(self.bridge, request.get("target"))
                elif action == native_guest_npc.CLIENT_ACTION:
                    result = await native_guest_npc.client_fixture(self, action)
                elif action == native_wire_board.FIXTURE and self.wire_board:
                    selection = native_wire_board.fixture_selection(self.last_game.get("map"), request.get("target"))
                    self.last_game = await self.bridge.command(native_wire_board.FIXTURE, *selection, timeout=4)
                    result = {"native_wire_board": self.last_game.get("native_wire_board", {})}
                elif action == native_wire_board.STOCK_F_FIXTURE and self.wire_board:
                    selection = native_wire_board.stock_fixture_board(self.last_game.get("map"), request.get("target"))
                    self.last_game = await self.bridge.command(native_wire_board.STOCK_F_FIXTURE, *selection, timeout=4)
                    result = {"native_wire_board_stock": self.last_game.get("native_wire_board_stock", {})}
                elif action == native_wire_board.STOCK_FIXTURE and self.wire_board:
                    selection = native_wire_board.stock_fixture_selection(
                        self.last_game.get("map"), request.get("target"),
                        self.last_game.get("native_wire_board_stock", {}).get("state") == "visible")
                    self.last_game = await self.bridge.command(action, *selection, timeout=4)
                    result = {"native_wire_board_stock": self.last_game.get("native_wire_board_stock", {})}
                elif action == "native-guest-reload-input-fixture":
                    pawn = self.last_game.get("pawns", {}).get("local", {}).get("name")
                    if not pawn or self.last_game.get("state") != "connected":
                        raise ValueError("Connect the staged reload input client first")
                    self.last_game = await self.bridge.command(action, pawn, timeout=5)
                    result = {"native_guest_reload_fixture": self.last_game.get("native_guest_reload_fixture", {})}
                elif action == "native-guest-primary-input-fixture" and self.guest_primary_input:
                    if not self.primary_scope or self.last_game.get("state") != "connected":
                        raise ValueError("Equip an authenticated stock guest weapon before exercising primary input")
                    fixture_arguments = ()
                    if self.primary_scope[3] in native_loot.PRY_TOOL_ACTIONS:
                        crate = request.get("target")
                        if not isinstance(crate, str) or not (native_loot.lockable_container(crate, self.last_game.get("map"))
                                or crate in self.last_game.get(native_stock_door.KEY, {})):
                            raise ValueError("The pry tool input fixture needs a stock locked container or hinged door on the current map")
                        fixture_arguments = (crate,)
                    self.last_game = await self.bridge.command(action, self.primary_scope[1], *fixture_arguments, timeout=5)
                    result = {"native_guest_primary_fixture": self.last_game.get("native_guest_primary_fixture", {})}
                elif action == "native-guest-primary-publication-fixture" and self.guest_primary_input:
                    if not self.primary_scope or self.last_game.get("state") != "connected":
                        raise ValueError("Connect the staged primary input guest before reading its publication")
                    self.last_game = await self.bridge.command(action, self.primary_scope[1], timeout=4)
                    result = {key: self.last_game.get(key, {}) for key in
                              ("native_guest_primary_scope", "native_guest_primary_publication")}
                elif action == native_guest_melee.INPUT_FIXTURE and self.guest_primary_input:
                    edge = request.get("target")
                    if (not self.primary_scope or self.primary_scope[3] not in native_guest_melee.KINDS
                            or self.last_game.get("state") != "connected" or edge not in ("press", "release", "tap")):
                        raise ValueError("The melee input fixture requires a scoped stock weapon and a press, release or tap")
                    self.last_game = await self.bridge.command(action, self.primary_scope[1], edge, timeout=4)
                    result = {native_guest_melee.INPUT_FIXTURE_KEY: self.last_game[native_guest_melee.INPUT_FIXTURE_KEY]}
                elif action == native_smg_hold.LOCAL_FIXTURE and self.guest_held_input:
                    edge, duration = request.get("target"), request.get("milliseconds")
                    if (edge not in ("press", "release") or duration is not None and
                            (edge != "press" or type(duration) is not int or not 300 <= duration <= 1800)):
                        raise ValueError("The held-fire fixture requires a scoped automatic weapon and a press or release")
                    observed = self.last_game.get("native_guest_primary_scope", {})
                    if observed.get("kind") not in native_smg_hold.HOLD_KINDS and self.transport.connected and not self.needs_travel:
                        await self.refresh_gameplay()
                        active = self.last_game.get("state") == "connected" and not self.server_transitioning
                        self.next_primary_renewal = 0
                        await self.sync_primary_scope(active)
                        observed = self.last_game.get("native_guest_primary_scope", {})
                    if observed.get("kind") not in native_smg_hold.HOLD_KINDS or not observed.get("pawn"):
                        raise ValueError("The held-fire fixture requires a scoped automatic weapon and a press or release")
                    delay = (str(duration),) if duration is not None else ()
                    self.last_game = await self.bridge.command(action, observed["pawn"], edge, *delay, timeout=4)
                    result = {"native_guest_held_fire_fixture": self.last_game.get("native_guest_held_fire_fixture", {})}
                elif action == native_guest_clock.FIXTURE and self.guest_clock:
                    if self.last_game.get("state") != "connected" or not self.last_game.get("native_guest_clock"):
                        raise ValueError("Connect and wait for an authenticated host clock frame")
                    snapshot = await self.bridge.command(action, timeout=4)
                    proof = snapshot.get("native_guest_clock_fixture", {})
                    if (proof.get("map"), proof.get("pawn"), proof.get("epoch")) != (
                        snapshot.get("map"), snapshot.get("pawns", {}).get("local", {}).get("name"), self.zone_epoch
                    ) or not proof.get("text") or proof.get("calls", 0) < 1:
                        raise RuntimeError("The original stock clock widget did not verify the host time")
                    self.last_game = snapshot
                    result = {"native_guest_clock_fixture": proof, "native_guest_clock": snapshot.get("native_guest_clock", {})}
                elif action == "native-inventory-view-fixture":
                    if self.last_game.get("state") != "connected":
                        raise ValueError("Connect the staged inventory viewer first")
                    target = request.get("target")
                    if target not in (None, "stock"):
                        raise ValueError("Unknown staged inventory view")
                    self.last_game = await self.bridge.command(action, *((target,) if target else ()), timeout=5)
                    result = {"native_inventory_view": self.last_game.get("native_inventory_view", {})}
                    if target:
                        result["stock_inventory_proof"] = self.last_game.get("ack", {}).get("message")
                elif action == "native-inventory-stock-use-click-fixture":
                    target = request.get("target")
                    item, separator, gesture = (target if isinstance(target, str) else "").partition("|")
                    if (not native_gold.valid_guid(item) or separator and gesture not in ("drag", "take-ammo", "drop")
                            or self.last_game.get("native_inventory_view", {}).get("state") != "stock"):
                        raise ValueError("Select an item on the mounted stock backpack")
                    self.last_game = await self.bridge.command(action, item, *((gesture,) if separator else ()), timeout=5)
                    result = {"stock_action": self.last_game.get(native_guest_drop_record.STOCK_ACTION_KEY, {})}
                elif action == native_loose_pickup.STOCK_CARD_FIXTURE:
                    target, separator, guid = (request.get("target") or "").partition("@")
                    actor = target.removeprefix("loose:")
                    if (not actor or (separator and guid != "drag" and not native_gold.valid_guid(guid))
                            or native_loose_pickup.actor_map(actor) != self.last_game.get("map")
                            or self.last_game.get("native_inventory_view", {}).get("state") != "stock"):
                        raise ValueError("Select an actor on the mounted stock Nearby Items panel")
                    raw_actor = actor.rsplit("|", 1)[-1]
                    self.last_game = await self.bridge.command(action, raw_actor, *((guid,) if separator else ()), timeout=5)
                    result = {"actor": actor, "proof": self.last_game.get("ack", {}).get("message")}
                elif action in native_guest_drop.STOCK_FIXTURES:
                    result = await native_guest_drop.stock_menu_fixture(
                        self, request.get("target"), path.stem, native_guest_drop.STOCK_FIXTURES[action],
                    )
                elif action == native_prop_carry.FIXTURE:
                    mode, _, target = (request.get("target") or "").partition("@")
                    if mode not in {"grab", "pickup", "lamp-use", "turn", "throw", "drop", "sample"}:
                        raise party.RuleError("native_prop_carry_fixture_unavailable")
                    arguments = target.split("|") if target else []
                    self.last_game = await self.bridge.command(action, mode, *arguments, timeout=6)
                    result = {"input": mode}
                    if mode == "sample":
                        result["sample"] = self.last_game["ack"]["message"]
                elif action == "native-client-remote-damage-fixture":
                    if not self.last_game.get("native_client_damage"):
                        raise ValueError("Connect and wait for the authenticated client damage guard")
                    self.last_game = await self.bridge.command(action, timeout=5)
                    result = {"native_client_damage": self.last_game.get("native_client_damage", {})}
                elif action in native_stash.VIEW_FIXTURES:
                    target = request.get("target")
                    if self.last_game.get("state") != "connected" or not native_stash.valid_view_fixture(action, target):
                        raise ValueError("Select a stock stash fixture target")
                    self.last_game = await self.bridge.command(action, target, timeout=5)
                    result = {native_stash.VIEW: self.last_game.get(native_stash.VIEW)}
                elif action == "native-shop-view-fixture" and self.invite.get("native_shop_view"):
                    choice = request.get("target")
                    if not native_shop_view.valid_fixture(choice):
                        raise ValueError("Select a qualified merchant fixture input")
                    self.last_game = await self.bridge.command(action, choice, timeout=5)
                    result = {"native_shop_view": self.last_game.get("native_shop_view", {})}
                elif action == native_guest_drop_projection.FIXTURE:
                    proof = await self.stack_drop_projection.fixture(self, request.get("target"))
                    result = {native_guest_drop_projection.KEY: proof}
                elif action == native_world_loot.FIXTURE:
                    self.last_game = await self.world_loot.fixture(self.bridge, self.last_game, request.get("target"))
                    result = {native_world_loot.KEY: self.last_game.get(native_world_loot.KEY, {})}
                elif action == "native-bag-projection-fixture":
                    self.last_game = await self.bridge.command(action, request.get("target") or "", timeout=5)
                    result = {"native_bag_projection_interaction": self.last_game.get("native_bag_projection_interaction", {})}
                elif action == native_loose_pickup.FIXTURE:
                    actor = native_loose_pickup.target_path(request.get("target"))
                    if not actor:
                        raise party.RuleError("loose_pickup_fixture_scope_unavailable")
                    self.last_game = await self.bridge.command(action, actor, timeout=5)
                    result = {"actor": actor}
                elif action in native_authored_pickup.FIXTURE_ENTRIES:
                    source = native_authored_pickup.select_source(self.last_game.get("map"), request.get("pickup_source"))
                    self.last_game = await self.bridge.command(action, source, timeout=5)
                    result = native_authored_pickup.fixture_proof(self.last_game, source, native_authored_pickup.FIXTURE_ENTRIES[action])
                elif action in native_dust_cabinet.GUEST_FIXTURES:
                    result = await native_dust_cabinet.check_guest_veto(self, action)
                elif action == native_loot.CRATE_DIAGNOSTIC and self.invite.get("native_loot_input"):
                    result = await native_loot.crate_diagnostic(self.bridge, self.last_game, request.get("target"))
                elif action == "native-loot-crate-fixture" and self.invite.get("native_loot_input"):
                    area = self.last_game.get("map")
                    crate = request.get("target") or native_loot.default_crate(area)
                    if not area or native_loot.crate_area(crate) != area:
                        raise ValueError("Select an exact authored crate on the current map")
                    self.last_game = await self.bridge.command(action, crate, timeout=5)
                    result = {"native_loot_crate_interaction": self.last_game.get("native_loot_crate_interaction", {})}
                elif action in (native_stock_door.FIXTURE, native_stock_door.INPUT_FIXTURE):
                    actor = request.get("target")
                    if not isinstance(actor, str) or actor not in self.last_game.get(native_stock_door.KEY, {}):
                        raise ValueError("Select an exact stock door in the current world")
                    args = ("guard", actor) if action == native_stock_door.FIXTURE else (actor,)
                    self.last_game = await self.bridge.command(action, *args, timeout=4)
                    result = {"actor": actor}
                elif action == native_stock_door.TRACE_FIXTURE:
                    self.last_game, result = await native_stock_door.trace_fixture(self.bridge, self.last_game, request.get("target"))
                elif action == "native-broker-input-fixture" and self.invite.get("native_broker_input"):
                    pawn = self.last_game.get("pawns", {}).get("local", {}).get("name")
                    if not pawn or self.last_game.get("state") != "connected":
                        raise ValueError("Connect the staged Broker station client first")
                    self.last_game = await self.bridge.command(action, pawn, timeout=5)
                    result = {"native_broker_input": self.last_game.get("native_broker_input", {})}
                elif action == native_dialogue.FIXTURE and self.dialogue_view:
                    target = request.get("target") or "open"
                    if (target not in ("open", *native_dialogue.ORDINALS) or self.last_game.get("state") != "connected"
                            or self.last_game.get("map") not in self.dialogue_view.maps):
                        raise ValueError("Connect the enrolled guest and choose a qualified stock dialogue fixture response")
                    self.last_game = await self.bridge.command(action, target, timeout=5)
                    proof = self.last_game.get("native_dialogue_view", {})
                    if proof.get("state") != "pending" or not proof.get("sequence"):
                        raise RuntimeError("The stock dialogue input did not return a pending response")
                    result = {"native_dialogue_view": proof}
                elif action == native_mosby_station_view.FIXTURE and self.mosby_station:
                    area = self.last_game.get("map")
                    profile = native_mosby_station_view.PROFILES.get(area)
                    if (self.last_game.get("state") != "connected" or profile is None
                            or area == native_mindcore.MAP and not self.mindcore_stage_ready(2)
                            or request.get("target") is not None):
                        raise ValueError("Connect the enrolled guest at a qualified stock exchange station")
                    self.last_game = await self.bridge.command(action, timeout=6)
                    proof = self.last_game.get(native_mosby_station_view.KEY, {})
                    if (proof.get("state") not in ("checking", "trading") or not proof.get("sequence")
                            or (proof.get("map"), proof.get("station")) != (area, profile.station)):
                        raise RuntimeError("The stock exchange station press did not verify")
                    result = {native_mosby_station_view.KEY: proof}
                elif action == native_mindcore_carry.FIXTURE and self.mindcore_carry:
                    pawn = self.last_game.get("pawns", {}).get("local", {}).get("name")
                    target = request.get("target")
                    operation, *aim = target.split("@") if isinstance(target, str) else ("",)
                    if (self.last_game.get("map") != native_mindcore.MAP or not pawn
                            or operation not in ("grab", "release", "turn")
                            or aim and (operation != "turn" or len(aim) != 2)):
                        raise ValueError("Select an exact staged guest Core carry input")
                    if aim:
                        native_mindcore_carry.angles(*aim)
                    self.last_game = await self.bridge.command(action, pawn, operation, *aim, timeout=6)
                    result = {"input": target, "aim": self.last_game.get(native_mindcore_carry.AIM)}
                elif action == native_datasilo_lift.FIXTURE and request.get("target") == "guard":
                    if self.last_game.get(native_datasilo_lift.KEY, {}).get("state") != "guarded":
                        raise ValueError("The exact staged guest lift guard is unavailable")
                    self.last_game = await self.bridge.command(action, "guard", timeout=5)
                    result = {native_datasilo_lift.KEY: self.last_game.get(native_datasilo_lift.KEY)}
                elif action == native_datasilo_door.FIXTURE and request.get("target") == "guard":
                    if self.last_game.get(native_datasilo_door.KEY, {}).get("state") != "guarded":
                        raise ValueError("The exact staged upper door guard is unavailable")
                    self.last_game = await self.bridge.command(action, "guard", timeout=5)
                    result = {native_datasilo_door.KEY: self.last_game.get(native_datasilo_door.KEY)}
                elif action == native_mindcore_view.FIXTURE and self.mindcore_view:
                    if not self.mindcore_stage_ready() or request.get("target") is not None:
                        raise ValueError("The exact stock MindCore upload is unavailable")
                    self.last_game = await self.bridge.command(action, timeout=6)
                    proof = self.last_game.get(native_mindcore_view.KEY, {})
                    if (proof.get("state") not in native_mindcore_view.WAITING or not proof.get("sequence")
                            or proof.get("pawn") != self.last_game.get("pawns", {}).get("local", {}).get("name")):
                        raise RuntimeError("The stock MindCore tape press did not verify")
                    result = {native_mindcore_view.KEY: proof}
                elif action == "native-wipe-view-key-fixture" and self.wipe_view:
                    self.last_game = await self.wipe_view.fixture(action, request.get("target"))
                    result = {"native_wipe_view": self.last_game.get("native_wipe_view", {})}
                elif action == "native-interaction-fixture":
                    self.last_game = await self.bridge.command(action, timeout=5)
                    result = {"native_interaction_fixture": True}
                elif action in {"native-anomaly-field-fixture", "native-placed-anomaly-guest-fixture", "native-canister-guest-guard-fixture",
                                "native-fixed-explosive-guest-guard-fixture"}:
                    self.last_game = await self.bridge.command(action, request.get("target") or "-", timeout=4)
                    result = {"native_anomaly_field": self.last_game.get("native_anomaly_field", {})}
                elif action == native_enemy_shells.FIXTURE and self.transport.game_access:
                    self.last_game, proof = await native_enemy_shells.fixture(
                        self.bridge, self.last_game, self.zone_epoch, request.get("target"),
                    )
                    result = {"native_enemy_shell_fixture": proof}
                elif action == "native-rest-guest-interaction-fixture":
                    pawn = self.last_game.get("pawns", {}).get("local", {}).get("name")
                    if not pawn or self.last_game.get("state") != "connected":
                        raise ValueError("Connect the enrolled stock rest guest first")
                    snapshot = await self.bridge.command(action, pawn, timeout=6)
                    result = {"native_rest_guard": snapshot.get("native_rest_guard", {})}
                elif action in ("interact", "buy", "keep", *GUEST_NATIVE_ACTIONS):
                    result = await self.gameplay_action(action, request.get("operation_id") or path.stem,
                                                        request.get("target"), request.get("retained"))
                elif action == "leave-session":
                    if not self.invite.get("native_zones"):
                        raise ValueError("Open a native co-op guest session to save and leave")
                    result = await self.leave_session(request.get("operation_id") or path.stem)
                elif action == "stop":
                    self.stopping = True
                    result = {"stopping": True}
                else:
                    raise ValueError("Action unavailable on the client")
                self.control.event("client_command", action=action, command_id=path.stem)
                self.control.respond(path, True, **result)
            except (ValueError, OSError, RuntimeError, TimeoutError) as error:
                self.control.respond(path, False, error=str(error))

    def stock_interaction_scope(self):
        game = self.last_game
        pawn = game.get("pawns", {}).get("local", {}).get("name")
        area = game.get("map")
        if (not self.stopping and self.transport.connected and game.get("state") == "connected"
                and not game.get("native_guest_binding_pending")
                and not self.needs_travel and not self.server_transitioning and area == self.expected_zone
                and self.host_session and self.zone_epoch and pawn
                and (game.get(NATIVE_RESIDENT_GUEST_STATUS) is not True or self.guest_inventory_bootstrap.ready(self))):
            return self.host_session, self.zone_epoch, area, pawn
        return None

    def resident_stock_door_inputs(self, visit, deferred):
        rows = self.match_resident_stock_presses(visit, deferred, self.bridge.stock_door_presses())
        for session, epoch, scope, _, _, sequence, target in rows:
            operation = uuid.uuid5(uuid.NAMESPACE_OID, f"{session}:{epoch}:{scope}:stock-door:{sequence}").hex
            yield operation, target, sequence

    def resident_power_inputs(self, visit, deferred):
        presses = [(*scoped, sequence, target) for scoped, sequence, target in self.bridge.resident_power_presses()]
        for session, epoch, save, _, _, sequence, target in self.match_resident_stock_presses(visit, deferred, presses):
            operation = uuid.uuid5(self.bridge.input_namespace, f"{session}:{epoch}:{save}:power:{sequence}")
            yield operation.hex, target

    def resident_world_loot_metadata(self, visit):
        scope = self.last_game.get("save_scope")
        if visit is None or not isinstance(scope, str):
            return None
        session, epoch, area, pawn = visit
        metadata = "@".join((session, epoch, scope, pawn))
        return metadata if native_world_loot.resident_scope(metadata, area) is not None else None

    def match_resident_stock_presses(self, visit, deferred, arrivals):
        if not deferred and not arrivals:
            return
        # A stock press can reach the mailbox before the worker sees its
        # authenticated pawn and scoped save after joining or reconnecting.
        expected = self.host_session, self.zone_epoch, self.expected_zone
        ready = (*visit[:2], self.last_game.get("save_scope"), *visit[2:]) if visit else None
        now = time.monotonic()
        pending = (deferred.popleft() for _ in range(len(deferred)))
        incoming = ((now + _LOCAL_STOCK_SCOPE_GRACE, row) for row in arrivals)
        for deadline, row in chain(pending, incoming):
            session, epoch, _, area, *_ = row
            if deadline <= now or (session, epoch, area) != expected:
                continue
            if row[:5] == ready:
                yield row
            elif len(deferred) < _LOCAL_STOCK_INPUT_BACKLOG:
                deferred.append((deadline, row))

    def resident_world_loot_inputs(self, visit, deferred):
        rows = self.match_resident_stock_presses(visit, deferred, self.bridge.resident_world_loot_presses())
        for session, epoch, _, _, _, projection, identity, sequence, heard in rows:
            operation = uuid.uuid5(self.bridge.input_namespace, f"{session}:{epoch}:stock-loot:{projection}:{identity}:{sequence}")
            target = f"world-loot:{projection}:{identity}:{sequence}"
            yield operation.hex, target + ":heard" if heard else target

    def resident_placed_pickup_inputs(self, visit, deferred):
        rows = self.match_resident_stock_presses(visit, deferred, self.bridge.resident_placed_pickup_presses())
        for session, epoch, selected, _, _, source, class_path, sequence, auto_equip in rows:
            operation = uuid.uuid5(self.bridge.input_namespace, f"{session}:{epoch}:{selected}:placed-pickup:{sequence}").hex
            try:
                yield operation, native_resident_placed_pickup.target(epoch, source, class_path, auto_equip=auto_equip)
            except ValueError:
                continue

    def _same_stock_input_visit(self, scope, save_scope):
        game = self.last_game
        pawn = game.get("pawns", {}).get("local", {}).get("name")
        if pawn is None and game.get(NATIVE_RESIDENT_GUEST_STATUS) is True and game.get("server_connection") is True:
            # The native guest observer emits this identity only while the
            # same private save and stock connection still hold the pawn.
            pawn = game.get("native_guest_binding_pending")
        return (not self.stopping and not self.needs_travel and self.expected_zone == scope[2]
                and (self.host_session, self.zone_epoch, game.get("map"), pawn, game.get("save_scope"))
                == (*scope, save_scope) and game.get("state") in ("connected", "disconnected"))

    async def request_resident_stock_outcome(self, scope, save_scope, action, operation, target, *,
                                             slots, retryable, **options):
        delay = .12
        while self._same_stock_input_visit(scope, save_scope):
            # Keep the consumed stock press and its operation ID through link
            # loss so the host can return the original result on reattach.
            if not self.suspended and self.stock_interaction_scope() == scope:
                async with slots:
                    if (self._same_stock_input_visit(scope, save_scope) and not self.suspended
                            and self.stock_interaction_scope() == scope):
                        try:
                            return await self.gameplay_action(action, operation, target, **options)
                        except link.LinkError:
                            pass
                        except RuntimeError as error:
                            if str(error) != "game_connection_unavailable":
                                raise
                        except ValueError as error:
                            if str(error) not in retryable:
                                raise
            await asyncio.sleep(delay)
            delay = min(.65, delay * 2)
        raise ValueError("The stock interaction visit changed")

    async def finish_resident_placed_pickup(self, scope, save_scope, operation, target):
        _, source, class_path = native_resident_placed_pickup.parse_target(target)
        view = self.resident_placed_pickup_view
        try:
            reply = await self.request_resident_stock_outcome(
                scope, save_scope, native_resident_placed_pickup.ACTION, operation, target,
                slots=self.stock_pickup_slots, retryable=_STOCK_PICKUP_RETRY_REASONS)
        except (OSError, RuntimeError, ValueError) as error:
            if not self._same_stock_input_visit(scope, save_scope) or self.stock_interaction_scope() != scope:
                return
            view.observe_publication(self, scope, self.placed_pickup_frame())
            with contextlib.suppress(OSError, RuntimeError, ValueError):
                if str(error) == "native_placed_pickup_already_claimed":
                    await view.retire(self, scope, source, class_path)
                else:
                    await view.restore(self, scope, source, class_path)
            self.control.event("interaction_rejected", operation_id=operation, reason=str(error))
            return

        if not self._same_stock_input_visit(scope, save_scope) or self.stock_interaction_scope() != scope:
            return
        claimed = reply.get(native_loose_pickup.PROOF, {})
        inventory = reply.get(native_inventory_grant.PICKUP)
        if (not isinstance(claimed, dict) or
                (claimed.get("actor"), claimed.get("class_path"), claimed.get("epoch"), claimed.get("owner")) !=
                (source, class_path, scope[1], self.invite["character_id"])):
            self.control.event("native_resident_placed_pickup_reply_unmatched", operation_id=operation)
            return
        view.observe_publication(self, scope, self.placed_pickup_frame())
        present = partial(view.present_claim, self, scope, claimed,
                          auto_equip=native_resident_placed_pickup.wants_auto_equip(target))
        try:
            if credit := claimed.get("wallet_credit"):
                native_resident_placed_pickup.verified_cash(class_path, credit)
                await view.retire(self, scope, source, class_path)
                return
            applied = False
            if isinstance(inventory, dict):
                _, applied = await self.guest_ui.present_pickup(self, scope, operation, claimed, inventory, present)
            if applied:
                await view.retire(self, scope, source, class_path)
            else:
                self.guest_ui.queue_stock_inventory(self)
        except (OSError, RuntimeError, ValueError) as error:
            self.guest_ui.queue_stock_inventory(self)
            self.control.event("native_resident_placed_pickup_projection_deferred", operation_id=operation, reason=str(error))

    async def finish_resident_drop_report(self, scope, save_scope, operation, target):
        delay = .1
        while self._same_stock_input_visit(scope, save_scope):
            # The stock event was consumed when it entered this worker. Keep its
            # operation until the same pawn can send it again after a link interruption.
            if not self.suspended and self.stock_interaction_scope() == scope:
                try:
                    await self.gameplay_action(resident_drops.REPORT, operation, target)
                    self.world_loot_wake.set()
                    return
                except (OSError, RuntimeError):
                    pass
                except ValueError as error:
                    if str(error) not in (resident_drops.PENDING, "guest_not_active", "native_actions_busy",
                                          "game_snapshot_unavailable", "native_drop_scope_unavailable"):
                        if (self._same_stock_input_visit(scope, save_scope) and self.stock_interaction_scope() == scope
                                and (metadata := self.resident_world_loot_metadata(scope))):
                            actor = json.loads(target)["actor"]
                            with contextlib.suppress(OSError, RuntimeError):
                                await self.bridge.command(resident_drops.RELEASE, scope[1], actor, scope[2], metadata,
                                                          timeout=1, update_status=False)
                        self.control.event("native_resident_inventory_drop_refused", operation_id=operation, reason=str(error))
                        return
            await asyncio.sleep(delay)
            delay = min(.65, delay * 2)

    async def report_resident_drop_state(self, scope, target):
        if self.stock_interaction_scope() != scope:
            return
        try:
            await self.gameplay_action(resident_drops.MOTION, uuid.uuid4().hex, target)
        except (OSError, RuntimeError, ValueError, link.LinkError) as error:
            self.control.event("native_resident_inventory_drop_motion_deferred", reason=str(error))

    def publish_resident_drop_motion(self, scope, selected, drop_requests) -> None:
        poses = []
        try:
            for visit, save_scope, _, identity, motion, transform in self.bridge.resident_drop_motion(scope[2]):
                if visit != scope or save_scope != selected:
                    continue
                if motion is None:
                    reliable = f"gone@{scope[1]}@{identity}"
                else:
                    packet = resident_drops.pack_pose(scope[1], identity, time.monotonic_ns(), motion.pose(), transform)
                    poses.append(packet)
                    reliable = (resident_drops.encode_reliable_pose(packet)
                                if motion in (resident_drops.Motion.SETTLED, resident_drops.Motion.REPORT_HELD,
                                              resident_drops.Motion.REPORT_RELEASE) else None)
                key = scope, identity, motion
                if reliable is not None and key not in drop_requests:
                    drop_requests[key] = asyncio.create_task(self.report_resident_drop_state(scope, reliable))
        finally:
            if poses:
                send_batch = getattr(self.transport, "send_drop_poses", None)
                send_pose = getattr(self.transport, "send_drop_pose", None) if send_batch is None else None
                if send_batch is not None:
                    send_batch(tuple(poses))
                elif send_pose is not None:
                    for packet in poses:
                        send_pose(packet)

    @staticmethod
    async def wait_stock_input(ready: asyncio.Event | None, timeout: float = .012) -> None:
        if ready is None:
            await asyncio.sleep(timeout)
            return
        # Keep polling visit changes, completed requests, and pending FIFO entries.
        with contextlib.suppress(TimeoutError):
            async with asyncio.timeout(timeout):
                await ready.wait()
        ready.clear()

    async def run_stock_interactions(self, ready: asyncio.Event | None = None) -> None:
        interact = asyncio.Queue(maxsize=_LOCAL_STOCK_INPUT_BACKLOG)
        controls = asyncio.Queue(maxsize=_LOCAL_STOCK_INPUT_BACKLOG)
        ladders = asyncio.Queue(maxsize=_LOCAL_STOCK_INPUT_BACKLOG)
        ladder_worker = None
        ladder_binding = None
        pickups = self.stock_pickup_requests
        deferred_world_loot, deferred_placed_pickups = self.deferred_stock_pickups
        deferred_doors, deferred_power, deferred_ladders = deque(), deque(), deque()
        power_slots = asyncio.Semaphore(4)
        power_requests = {}
        drop_requests = {}
        latest_drop_source = self.stock_drop_sources
        latest_power_request = {}

        def ladder_owner(scope):
            if scope is not None:
                game = self.last_game
                return (scope, game.get("save_scope") if game.get(NATIVE_RESIDENT_GUEST_STATUS) is True else None)
            if ladder_binding and ladder_binding[1] is not None and self._same_stock_input_visit(*ladder_binding):
                return ladder_binding
            return None

        async def report_power(scope, operation, target, previous, binding):
            if previous is not None:
                await asyncio.shield(previous)
            if binding is not None:
                await self.finish_stock_interaction(scope, operation, target, power_report=binding)
            else:
                async with power_slots:
                    await self.finish_stock_interaction(scope, operation, target)

        async def report_drop(scope, save_scope, operation, target, source, previous):
            try:
                if previous is not None:
                    await asyncio.shield(previous)
                await self.finish_resident_drop_report(scope, save_scope, operation, target)
            finally:
                if latest_drop_source.get(source) is asyncio.current_task():
                    latest_drop_source.pop(source)

        workers = [asyncio.create_task(self.run_stock_input_queue(queue)) for queue in (interact, controls)]
        try:
            while not self.stopping:
                for worker in workers:
                    if worker.done():
                        await worker
                for requests in (self.stock_door_requests, pickups, drop_requests):
                    for target, request in tuple(requests.items()):
                        if request.done():
                            del requests[target]
                            await request
                for request, key in tuple(power_requests.items()):
                    if request.done():
                        del power_requests[request]
                        if latest_power_request.get(key) is request:
                            del latest_power_request[key]
                        await request
                scope = self.stock_interaction_scope()
                binding = ladder_owner(scope)
                if binding != ladder_binding:
                    if ladder_worker is not None:
                        ladder_worker.cancel()
                        await asyncio.gather(ladder_worker, return_exceptions=True)
                        scope = self.stock_interaction_scope()
                        binding = ladder_owner(scope)
                        ladders = asyncio.Queue(maxsize=_LOCAL_STOCK_INPUT_BACKLOG)
                    ladder_worker = (asyncio.create_task(self.run_stock_input_queue(ladders, ladder_save=binding[1]))
                                     if binding is not None else None)
                    ladder_binding = binding
                if ladder_worker is not None and ladder_worker.done():
                    await ladder_worker
                self.prop_carry.poll_local_edges(scope)
                inputs = self.bridge.interactions() if self.bridge.stock_interaction_ready(crates=False) else ()
                door_sequences = {}
                resident = self.last_game.get(NATIVE_RESIDENT_GUEST_STATUS) is True
                if resident or getattr(self.bridge, "resident_guest_native_status", False) is True:
                    pickup_visit = scope if resident else None
                    world_loot = tuple(self.resident_world_loot_inputs(pickup_visit, deferred_world_loot))
                    placed_pickups = tuple(self.resident_placed_pickup_inputs(pickup_visit, deferred_placed_pickups))
                if resident:
                    inputs = [edge for edge in inputs if not native_stock_door.target_actor(edge[1])
                              and not native_world_loot.target_parts(edge[1])]
                    controls_in_order = []
                    for operation, target, sequence in self.resident_stock_door_inputs(scope, deferred_doors):
                        controls_in_order.append((sequence, operation, target))
                        door_sequences[operation] = sequence
                    for operation, target in self.resident_power_inputs(scope, deferred_power):
                        if outcome := native_stock_switch.linked_outcome(target):
                            controls_in_order.append((int(outcome[2]), operation, target))
                        else:
                            inputs.append((operation, target))
                    # A latch and its hinge use the same native input sequence,
                    # even though the mailbox reports them in separate lanes.
                    inputs.extend((operation, target) for _, operation, target in sorted(controls_in_order))
                    inputs.extend(native_ladder.resident_inputs(self, scope, deferred_ladders))
                    inputs.extend(world_loot)
                    for identity, sequence, station in self.bridge.resident_broker_presses():
                        if scope is not None and identity == (*scope[:2], self.last_game.get("save_scope"), *scope[2:]):
                            operation = uuid.uuid5(self.bridge.input_namespace, f"{scope[1]}:broker:{sequence}").hex
                            inputs.append((operation, f"{scope[1]}|{station}"))
                    for identity, sequence, speaker, quest in self.bridge.resident_broker_offers():
                        if scope is not None and identity == (*scope[:2], self.last_game.get("save_scope"), *scope[2:]):
                            operation = uuid.uuid5(self.bridge.input_namespace, f"{scope[1]}:broker-offer:{sequence}").hex
                            inputs.append((operation, native_board_contract.menu_target(scope[1], speaker, quest)))
                    if scope is not None:
                        selected = self.last_game.get("save_scope")
                        if (room := _LOCAL_STOCK_INPUT_BACKLOG - len(drop_requests)) > 0:
                            for visit, save_scope, _, serial, target in self.bridge.resident_drop_inputs(scope[2], limit=room):
                                if visit != scope or save_scope != selected:
                                    continue
                                operation = uuid.uuid5(self.bridge.input_namespace, f"{scope[1]}:{save_scope}:stock-drop:{serial}").hex
                                if operation not in drop_requests:
                                    report = json.loads(target)
                                    source = (scope, report.get("split", {}).get("source", report["guid"]))
                                    task = asyncio.create_task(report_drop(
                                        scope, save_scope, operation, target, source, latest_drop_source.get(source)))
                                    drop_requests[operation] = latest_drop_source[source] = task
                        self.publish_resident_drop_motion(scope, selected, drop_requests)
                        for operation, target in placed_pickups:
                            key = scope, target
                            if key not in pickups and len(pickups) < _LOCAL_STOCK_INPUT_BACKLOG:
                                pickups[key] = asyncio.create_task(self.finish_resident_placed_pickup(
                                    scope, selected, operation, target))
                if scope is not None:
                    for operation, target in inputs:
                        loot = native_world_loot.target_parts(target)
                        loose = native_loose_pickup.target_path(target)
                        if loot or loose or target in native_authored_pickup.SOURCES:
                            item = scope, loot[:2] if loot else (loose or target)
                            if item in pickups:
                                continue
                            if len(pickups) >= _LOCAL_STOCK_INPUT_BACKLOG:
                                self.control.event("interaction_rejected", operation_id=operation, reason="stock_input_queue_full")
                            else:
                                pickups[item] = asyncio.create_task(self.finish_stock_interaction(scope, operation, target))
                            continue
                        if actor := native_stock_switch.independent_actor(target):
                            if len(power_requests) >= _LOCAL_STOCK_INPUT_BACKLOG:
                                self.control.event("interaction_rejected", operation_id=operation, reason="stock_input_queue_full")
                            else:
                                key = scope, actor
                                outcome = native_stock_switch.local_outcome(target) if resident else None
                                binding = (self.last_game.get("save_scope"), outcome, power_slots) if outcome else None
                                request = asyncio.create_task(report_power(scope, operation, target,
                                                                           latest_power_request.get(key), binding))
                                latest_power_request[key] = request
                                power_requests[request] = key
                            continue
                        if native_ladder.target_parts(target):
                            queue = ladders
                        elif (native_stock_door.target_actor(target) or native_stock_switch.input_target(target)
                              or native_stock_switch.linked_outcome(target)):
                            # Linked switches and door latches stay ordered together.
                            queue = controls
                        else:
                            queue = interact
                        try:
                            sequence = door_sequences.get(operation)
                            request = (scope, operation, target)
                            queue.put_nowait(request if sequence is None else (*request, sequence))
                        except asyncio.QueueFull:
                            self.control.event("interaction_rejected", operation_id=operation, reason="stock_input_queue_full")
                await self.wait_stock_input(ready)
        finally:
            if ladder_worker is not None:
                workers.append(ladder_worker)
            for worker in workers:
                worker.cancel()
            await asyncio.gather(*workers, return_exceptions=True)
            requests = (*self.stock_door_requests.values(), *pickups.values(), *power_requests, *drop_requests.values())
            for request in requests:
                request.cancel()
            for request in requests:
                with contextlib.suppress(asyncio.CancelledError):
                    await request
            self.stock_door_requests.clear()
            pickups.clear()
            latest_drop_source.clear()
            deferred_world_loot.clear()
            deferred_placed_pickups.clear()

    async def run_stock_input_queue(self, queue, *, ladder_save=None) -> None:
        while not self.stopping:
            request = await queue.get()
            if ladder_save is None:
                await self.dispatch_stock_interaction(*request)
            else:
                await self.finish_stock_interaction(*request, ladder_save=ladder_save)

    async def check_resident_crate_projection(self, scope, crate, roll):
        if self.stock_interaction_scope() != scope or not isinstance(roll, str) or not party.REQUEST_ID.fullmatch(roll):
            return None
        try:
            reply = await self.gameplay_action(native_loot.PROJECTION_PERMISSION, uuid.uuid4().hex,
                                               f"{scope[1]}@{roll}@{crate}")
            if self.stock_interaction_scope() == scope:
                if reply.get("native_loot_projection_allowed") is True:
                    return "retained"
                if reply.get("native_loot_projection_expired") is True:
                    return "expired"
        except (OSError, RuntimeError, ValueError, *_REQUEST_HANDLER_ERRORS):
            return None
        finally:
            self.world_loot_wake.set()

    async def project_world_loot(self) -> None:
        timing = {"worker_frame_start_us": time.monotonic_ns() // 1000} if self.trace_crate_timing else None
        game = self.last_game
        area, session, zone = game.get("map"), self.host_session, self.zone_epoch
        resident = game.get(NATIVE_RESIDENT_GUEST_STATUS) is True
        connection = self.stock_join_generation
        scope = self.stock_interaction_scope() if resident else None
        metadata = self.resident_world_loot_metadata(scope) if resident else None
        if resident and not metadata:
            return
        version = game.get(native_world_loot.CAPABILITY, 0)
        motion_packets = self.transport.take_loot_motion()
        if not self.invite.get("native_loot_input") and version < 1:
            return
        active = (self.transport.connected and self.transport.game_access and game.get("state") == "connected"
                  and area == self.expected_zone and not self.needs_travel and not self.server_transitioning
                  and not self.stopping)
        fresh = active and time.monotonic() - self.gameplay_seen < 2
        if resident and not fresh:
            # A stale snapshot must never retire the owner's original stock drop.
            return
        gameplay = self.gameplay
        rolls = gameplay.get(native_loot.STATE_KEY, {})
        local_crates = ()
        if self.provisional_crate_rolls:
            scope = self.stock_interaction_scope()
            local_rolls = {crate: roll for crate, (visit, roll, _) in self.provisional_crate_rolls.items()
                           if visit == scope and (crate not in rolls or self.world_loot.crate_roll_expired(
                               metadata, crate, rolls[crate].get("id")))}
            local_crates = local_rolls.keys()
            rolls = {**rolls, **local_rolls}
        motion = self.loot_motion_playback.frame(
            motion_packets, area, zone, active=active and version >= 1, now=time.monotonic(),
        )
        try:
            # The authenticated host visit survives a transport reconnect. Its
            # stock actor bindings must survive that same interval.
            generation = session if resident else f"{session}:{self.stack_drop_projection.admission}"
            if resident:
                stock = {crate: roll for crate, roll in rolls.items()
                         if native_crate_outcome.supported(crate, area, resident=True)
                         and (not native_loot.resident_vehicle(crate, area)
                              or isinstance(roll, dict) and (roll.get("map"), roll.get("crate")) == (area, crate)
                              and native_loot.valid_lid_angle(native_loot.random_lid(crate), roll.get("lid_roll")))}
                drops = gameplay.get(native_guest_drop_record.STATE, {})
                take = getattr(self.transport, "take_drop_poses", None)
                if isinstance(drops, dict) and take is not None:
                    drops = self.resident_drop_motion.apply(drops, scope, take(), time.monotonic())
                snapshot = await self.world_loot.sync(
                    self.bridge, game, stock, generation, zone, active=fresh, timing=timing, resident=metadata,
                    player_drops=drops, mushroom_frame=gameplay.get(native_mushrooms.KEY),
                    resident_drop_actors={key: row["local_actor"] for key, row in drops.items() if "local_actor" in row},
                    resident_drop_motion={key: row["moving"] for key, row in drops.items() if "moving" in row},
                    local_crates=local_crates, check_crate_permission=partial(self.check_resident_crate_projection, scope))
            else:
                snapshot = await self.world_loot.sync(
                    self.bridge, game, rolls, generation, zone, active=fresh,
                    enemy_frame=gameplay.get(native_enemy_shells.FRAME_KEY) if fresh and version >= 1
                    and area in native_enemy_loot.BY_MAP else None,
                    enemy_rolls=gameplay.get(native_enemy_loot.STATE_KEY),
                    stock_enemy_drops=gameplay.get(native_stock_enemy_drops.STATE),
                    enemy_motion=motion,
                    carried=gameplay.get(native_world_loot.MOVING),
                    player_drops=gameplay.get(native_guest_drop_record.STATE)
                    if version >= native_world_loot.SHARED_PICKUPS_VERSION else None,
                    mushroom_frame=gameplay.get(native_mushrooms.KEY),
                    quest_package=gameplay.get(native_host_dig_live.PACKAGE_FRAME),
                    preview_visit=self.stock_interaction_scope() if active else None,
                    timing=timing,
                )
        except (OSError, RuntimeError, TimeoutError, ValueError) as error:
            if self.world_loot.last_error != str(error):
                self.world_loot.last_error = str(error)
                self.control.event("world_loot_projection_unavailable", reason=str(error))
        else:
            current = self.last_game
            if ((self.host_session, self.zone_epoch) == (session, zone)
                    and (not resident or self.stock_join_generation == connection
                         and self.stock_interaction_scope() == scope
                         and self.resident_world_loot_metadata(scope) == metadata)
                    and (current.get("map"), current.get("state")) == (area, game.get("state"))
                    and current.get("pawns", {}).get("local", {}).get("name")
                    == game.get("pawns", {}).get("local", {}).get("name")):
                if resident and snapshot.get("sequence", 0) < current.get("sequence", 0):
                    self.last_game = self.world_loot.with_resident_readbacks(current, generation, zone)
                elif snapshot.get("sequence", 0) >= current.get("sequence", 0):
                    self.last_game = snapshot
        finally:
            if timing is not None and "bridge_ticket" in timing:
                self.control.event("native_crate_projection_timing", map=area, **timing)

    async def run_world_loot(self) -> None:
        failed = False
        while not self.stopping:
            await self.world_loot_wake.wait()
            self.world_loot_wake.clear()
            if self.stopping:
                return
            try:
                await self.project_world_loot()
            except (OSError, RuntimeError, ValueError, *_REQUEST_HANDLER_ERRORS) as error:
                if self.bridge.resident_guest_native_status is not True:
                    raise
                if not failed:
                    report_fault(self.control, "guest_world_update_retry", error, lane="loot-projection")
                failed = True
                # Re-read the current visit and snapshot on retry. The projection
                # uses exact actor identities and does not repeat a pickup or drop.
                await asyncio.sleep(link.STATE_INTERVAL)
                self.world_loot_wake.set()
            else:
                failed = False

    async def run_stock_crates(self) -> None:
        mailbox = self.bridge.local_bridge
        if mailbox is not None and self.bridge.resident_guest_native_status is True:
            async with mailbox.resident_crate_input_wake() as ready:
                await self._run_stock_crates(ready)
        else:
            await self._run_stock_crates(None)

    async def _run_stock_crates(self, ready: asyncio.Event | None) -> None:
        pending = {}
        deferred = {}
        lockpicks = deque()
        lockpick_task = None
        feedback = {}
        feedback_task = None
        slots = asyncio.Semaphore(4)
        visit = None

        def queue_lockpick(row, *, local_feedback):
            if len(lockpicks) >= _LOCAL_STOCK_INPUT_BACKLOG:
                return False
            lockpicks.append(row)
            if local_feedback:
                feedback[row["sequence"]] = row
            return True

        def waiting_for_lockpick(crate):
            return any(row["crate"] == crate for row in lockpicks)

        async def play_feedback(scope, row):
            if self.stock_interaction_scope() == scope:
                await self.show_lockpick_feedback(row["crate"], row["unlocked"] == "1", hinged=False)

        async def settle_crate(scope, operation, crate, sequence, source, outcome):
            async with slots:
                await self.finish_crate_interaction(scope, operation, crate, sequence, source, outcome)

        def schedule(scope, operation, crate, sequence, source, outcome):
            if crate in pending or crate in deferred:
                return
            if len(pending) + len(deferred) >= _LOCAL_STOCK_INPUT_BACKLOG:
                self.control.event("native_stock_crate_interaction_rejected", sequence=sequence, operation_id=operation,
                                   crate=crate, input_source=source, reason="stock_crate_backlog_full")
                return
            request = scope, operation, crate, sequence, source, outcome
            if waiting_for_lockpick(crate):
                deferred[crate] = request
            else:
                pending[crate] = asyncio.create_task(settle_crate(*request))

        async def cancel_pending():
            nonlocal lockpick_task, feedback_task
            tasks = list(pending.values())
            tasks.extend(task for task in (lockpick_task, feedback_task) if task is not None)
            for request in tasks:
                request.cancel()
            await asyncio.gather(*tasks, return_exceptions=True)
            pending.clear()
            deferred.clear()
            lockpicks.clear()
            feedback.clear()
            self.pending_lockpick_unlocks.clear()
            lockpick_task = None
            feedback_task = None

        try:
            while not self.stopping:
                scope = self.stock_interaction_scope()
                if scope != visit:
                    await cancel_pending()
                    visit = scope
                if feedback_task is not None and feedback_task.done():
                    await feedback_task
                    del feedback[next(iter(feedback))]
                    feedback_task = None
                if lockpick_task is not None and lockpick_task.done():
                    await lockpick_task
                    self.pending_lockpick_unlocks.pop(lockpicks.popleft()["sequence"], None)
                    lockpick_task = None
                for crate, request in tuple(pending.items()):
                    if request.done():
                        del pending[crate]
                        await request
                # Read new results before releasing any delayed open for that locker.
                if (self.last_game.get(NATIVE_RESIDENT_GUEST_STATUS) is True
                        or self.bridge.stock_interaction_ready(crates=True)):
                    await self.service_crate_interaction(scope, schedule=schedule, schedule_lockpick=queue_lockpick)
                for crate, request in tuple(deferred.items()):
                    if not waiting_for_lockpick(crate):
                        del deferred[crate]
                        pending[crate] = asyncio.create_task(settle_crate(*request))
                # Stock popups may wait for a game frame. Keep draining unrelated
                # crate inputs and report each lockpick after its own popup.
                if feedback_task is None and feedback:
                    feedback_task = asyncio.create_task(play_feedback(scope, next(iter(feedback.values()))))
                if lockpick_task is None and lockpicks and lockpicks[0]["sequence"] not in feedback:
                    lockpick_task = asyncio.create_task(self.finish_lockpick_result(scope, lockpicks[0]))
                await self.wait_stock_input(ready)
        finally:
            await cancel_pending()

    async def dispatch_stock_interaction(self, scope, operation, target, door_sequence=None) -> None:
        if self.stock_interaction_scope() != scope:
            return
        if self.bridge.local_bridge is not None and (actor := native_stock_door.target_actor(target)):
            key = (scope, actor) if self.last_game.get(NATIVE_RESIDENT_GUEST_STATUS) is True else actor
            if key not in self.stock_door_requests and len(self.stock_door_requests) < 4:
                self.stock_door_requests[key] = asyncio.create_task(
                    self.finish_stock_interaction(scope, operation, target, door_sequence))
                await asyncio.sleep(0)
            else:
                self.control.event("interaction_rejected", operation_id=operation, reason="stock_door_in_motion")
            return
        await self.finish_stock_interaction(scope, operation, target)

    async def finish_stock_interaction(self, scope, operation, target, door_sequence=None, *,
                                       power_report=None, ladder_save=None) -> None:
        if power_report is None and ladder_save is None and self.stock_interaction_scope() != scope:
            return
        started = time.monotonic()
        loot = native_world_loot.target_parts(target)
        resident_loot = loot and self.last_game.get(NATIVE_RESIDENT_GUEST_STATUS) is True
        pickup_metadata = self.resident_world_loot_metadata(scope) if resident_loot else None
        preview = (pickup_metadata, *loot) if pickup_metadata and len(loot) == 3 else None
        if preview is not None:
            self.world_loot.pending_previews.add(preview)
        try:
            if power_report is not None:
                result = await self.apply_stock_power_report(scope, operation, *power_report, resident=True)
            elif ladder_save is not None:
                result = await native_ladder.report(
                    self, scope, operation, target, save_scope=ladder_save, retryable=_STOCK_OUTCOME_RETRY_REASONS)
            else:
                result = await self.apply_stock_interaction(scope, operation, target)
        except (ValueError, OSError, RuntimeError) as error:
            self.control.event("interaction_rejected", operation_id=operation, reason=str(error))
            if (door_sequence and (actor := native_stock_door.target_actor(target))
                    and self.stock_interaction_scope() == scope
                    and (metadata := self.resident_world_loot_metadata(scope))):
                with contextlib.suppress(OSError, RuntimeError, TimeoutError):
                    await self.bridge.command("native-stock-door-preview-cancel", scope[2], metadata,
                                              str(door_sequence), actor, timeout=.75, update_status=False)
            if (resident_loot and isinstance(error, ValueError) and pickup_metadata and len(loot) == 3
                    and self.stock_interaction_scope() == scope
                    and self.resident_world_loot_metadata(scope) == pickup_metadata):
                await self.reconcile_refused_resident_pickup(scope, loot, pickup_metadata, str(error))
            elif (not resident_loot and self.stock_interaction_scope() == scope
                    and (target in native_authored_pickup.SOURCES or native_loose_pickup.target_path(target)
                         or loot or native_guest_drop_projection.target_parts(target))):
                with contextlib.suppress(OSError, RuntimeError, TimeoutError):
                    await self.bridge.command("native-pickup-cancel-preview", target, timeout=.75, update_status=False)
        else:
            self.control.event("local_interaction", operation_id=operation,
                               elapsed_ms=round((time.monotonic() - started) * 1000, 1), **result)
        finally:
            if preview is not None:
                self.world_loot.pending_previews.discard(preview)

    async def reconcile_refused_resident_pickup(self, scope, loot, metadata, reason):
        if reason in (native_loot.CLAIM_ORIGIN_PENDING, resident_drops.PENDING, native_resident_placed_pickup.PENDING):
            return
        try:
            if reason in ("native_loot_already_claimed", "native_loot_origin_changed",
                          "native_drop_already_claimed", "native_placed_pickup_already_claimed"):
                game = self.last_game
                projected = await self.world_loot.retire_claim(self.bridge, game, loot, resident=metadata)
                if self.last_game is game and self.stock_interaction_scope() == scope:
                    self.last_game = projected
                return
            epoch, identity, press = loot
            await self.bridge.command(native_world_loot.CANCEL_PREVIEW, epoch, identity, scope[2], metadata,
                                      str(press), timeout=.75, update_status=False)
        except (OSError, RuntimeError, ValueError) as error:
            self.control.event("native_world_pickup_reconciliation_deferred", reason=str(error))

    async def claim_world_loot(self, scope, operation, loot, action, claim):
        target = claim
        settlement = origin = None
        resident = self.last_game.get(NATIVE_RESIDENT_GUEST_STATUS) is True
        if resident and action == native_guest_drop_record.PICKUP_ACTION:
            action, target = resident_drops.CLAIM, f"{scope[1]}@{claim}"
        elif resident and action == native_mushrooms.CLAIM:
            action = native_resident_placed_pickup.ACTION
        if action == native_loot.CLAIM:
            guid, _, crate = claim.partition("@")
            if resident:
                target = native_loot.projected_claim_target(claim, loot[1], scope[1])
            pending = self.provisional_crate_rolls.get(crate)
            if pending and pending[0] == scope:
                _, local_roll, acknowledgement = pending
                roll_id = local_roll["id"]
                if native_world_loot.crate_identity(roll_id, guid) == loot[1]:
                    settlement, origin = acknowledgement, roll_id
                    target = f"{claim}@{origin}@{scope[1]}"

        recoverable = resident and action in (
            native_loot.CLAIM, resident_drops.CLAIM, native_resident_placed_pickup.ACTION)
        save_scope = self.last_game.get("save_scope")
        while True:
            try:
                if recoverable:
                    return await self.request_resident_stock_outcome(
                        scope, save_scope, action, operation, target, slots=self.stock_pickup_slots,
                        retryable=_STOCK_PICKUP_RETRY_REASONS, defer_pickup_cue=True)
                async with self.stock_pickup_slots:
                    if self.stock_interaction_scope() != scope:
                        raise ValueError("The stock pickup visit changed")
                    return await self.gameplay_action(action, operation, target, defer_pickup_cue=True)
            except ValueError as error:
                if settlement is None or str(error) != native_loot.CLAIM_ORIGIN_PENDING:
                    raise
                # A claim can reach the host before the roll. Release the slot
                # until that exact roll is accepted, independently of link loss.
                if await asyncio.shield(settlement) != origin:
                    raise ValueError("The party accepted a different stock crate roll")
                settlement = None

    async def present_confirmed_resident_pickup(self, scope, operation, loot, source, metadata, claimed, inventory):
        def current_visit():
            return (self.stock_interaction_scope() == scope
                    and self.resident_world_loot_metadata(scope) == metadata)

        game = self.last_game
        projected = None
        reason = None
        if isinstance(inventory, dict):
            present = partial(self.world_loot.present_claim, self, self.bridge, loot, operation, None,
                              generation=scope[0], source=source, resident=metadata)
            if not current_visit():
                return
            try:
                projected, applied = await self.guest_ui.present_pickup(
                    self, scope, operation, claimed, inventory, present)
                if not applied:
                    projected = None
                    reason = "The exact pickup inventory row did not apply"
            except (OSError, RuntimeError, ValueError) as error:
                reason = str(error) or type(error).__name__
        elif not claimed.get("wallet_credit"):
            reason = "The confirmed pickup did not contain its exact inventory row"
        if not current_visit():
            return
        if reason is not None:
            self.guest_ui.queue_stock_inventory(self)
            self.control.event("native_world_pickup_projection_deferred", operation_id=operation, reason=reason)
        if projected is None:
            # The host already settled the claim. Keep the item retired even
            # when local inventory presentation needs the next stock refresh.
            game = self.last_game
            try:
                projected = await self.world_loot.retire_claim(self.bridge, game, loot, resident=metadata)
            except (OSError, RuntimeError, ValueError) as error:
                self.control.event("native_world_loot_retirement_deferred", operation_id=operation, reason=str(error))
        if projected is not None and self.last_game is game and current_visit():
            self.last_game = projected

    async def present_resident_crate_pickup(self, scope, operation, loot, claim, source, metadata, inventory, result):
        claimed = result.get("native_loot_claim")
        if (not isinstance(claimed, dict) or source is None
                or f"{claimed.get('guid')}@{result.get('native_loot_crate')}" != claim
                or claimed.get("class_path") != source.class_path
                or claimed.get("claimed_by") != self.invite["character_id"]):
            raise RuntimeError("The confirmed pickup did not match the requested stock crate item")
        await self.present_confirmed_resident_pickup(scope, operation, loot, source, metadata, claimed, inventory)
        return result

    async def apply_stock_power_report(self, scope, operation, save, outcome, slots, *, resident):
        actor, power, sequence = outcome
        target = f"{actor}@{power}"

        def current_visit():
            return self.stock_interaction_scope() == scope and self.last_game.get("save_scope") == save

        try:
            if resident:
                result = await self.request_resident_stock_outcome(
                    scope, save, native_stock_switch.REPORT, operation, target, slots=slots,
                    retryable=_STOCK_POWER_RETRY_REASONS)
            else:
                result = await self.gameplay_action(native_stock_switch.REPORT, operation, target)
            if current_visit():
                await native_stock_switch.apply_interaction(
                    self, result.get(native_stock_switch.KEY), actor, sequence=sequence,
                    media_clock=result.get(native_stock_switch.MEDIA_CLOCK))
            return result
        except (ValueError, OSError, RuntimeError):
            if current_visit():
                with contextlib.suppress(OSError, RuntimeError, TimeoutError):
                    await self.bridge.command(native_stock_switch.RELEASE_LOCAL, actor, scope[2], sequence,
                                              timeout=.8, update_status=False)
            raise

    async def apply_stock_interaction(self, scope, operation, target):
        if isinstance(target, str) and any(target.startswith(f"{scope[1]}|{speaker}|")
                                           for speaker in native_broker.OFFER_ORIGINS):
            return await self.gameplay_action(native_broker.RESIDENT_ACCEPT, operation, target)
        if target == f"{scope[1]}|{native_broker.STATION}":
            result = await self.gameplay_action(native_broker.RESIDENT_INTERACT, operation, target)
            if self.stock_interaction_scope() == scope:
                self.guest_ui.queue_stock_inventory(self)
            return result
        if loot := native_world_loot.target_parts(target):
            action, claim = self.world_loot.claim_target(self.last_game, loot)
            source = self.world_loot.items.get(loot[1])
            resident = self.last_game.get(NATIVE_RESIDENT_GUEST_STATUS) is True
            metadata = self.resident_world_loot_metadata(scope) if resident else None
            if resident and (not metadata or action not in (
                    native_loot.CLAIM, native_guest_drop_record.PICKUP_ACTION, native_mushrooms.CLAIM)):
                raise ValueError("native_world_loot_intent_stale")
            if target.endswith(":heard"):
                self.pickup_playback.remember_preview(self.control, scope[2], scope[1], scope[0], operation)
            result = await self.claim_world_loot(scope, operation, loot, action, claim)
            cue = result.pop(native_pickup_audio.KEY, None)
            if self.stock_interaction_scope() == scope and (not resident or self.resident_world_loot_metadata(scope) == metadata):
                inventory = result.pop(native_inventory_grant.PICKUP, None)
                if resident and action in (native_guest_drop_record.PICKUP_ACTION, native_mushrooms.CLAIM):
                    if action == native_mushrooms.CLAIM:
                        claimed = result.get(native_loose_pickup.PROOF)
                        _, marker, _ = native_resident_placed_pickup.parse_target(claim)
                        matches = (isinstance(claimed, dict) and claimed.get("actor") == marker
                                   and claimed.get("owner") == self.invite["character_id"])
                    else:
                        claimed = result.get(native_guest_drop.RESULT)
                        matches = (isinstance(claimed, dict) and claimed.get("drop_id") == claim
                                   and claimed.get("claimed_by") == self.invite["character_id"])
                    if not matches or source is None or claimed.get("class_path") != source.class_path:
                        raise RuntimeError("The confirmed world pickup did not match the requested item")
                    await self.present_confirmed_resident_pickup(
                        scope, operation, loot, source, metadata, claimed, inventory)
                elif resident:
                    await self.present_resident_crate_pickup(scope, operation, loot, claim, source,
                                                             metadata, inventory, result)
                if resident:
                    if (cue and self.stock_interaction_scope() == scope
                            and self.resident_world_loot_metadata(scope) == metadata):
                        await self.pickup_playback.sync(self.bridge, self.control, self.last_game, cue, scope[1], scope[0])
                    return result
                applied = False
                try:
                    game = self.last_game
                    projected = None
                    claimed = result.get("native_loot_claim") or result.get(native_stock_enemy_drops.CLAIM_KEY)
                    if isinstance(inventory, dict) and isinstance(claimed, dict) and source is not None:
                        guid = claimed.get("guid")
                        reported = f"{guid}@{result.get('native_loot_crate')}" if action == native_loot.CLAIM else guid
                        if reported != claim or claimed.get("class_path") != source.class_path:
                            raise RuntimeError("The confirmed pickup did not match the requested world item")
                        present = partial(self.world_loot.present_claim, self, self.bridge, loot, operation, cue,
                                          generation=scope[0], source=source)
                        projected, applied = await self.guest_ui.present_pickup(
                            self, scope, operation, claimed, inventory, present)
                    if projected is None and self.stock_interaction_scope() == scope:
                        projected = await self.world_loot.present_claim(
                            self, self.bridge, loot, operation, cue, generation=scope[0])
                    if projected is None:
                        if self.stock_interaction_scope() == scope:
                            projected = await self.world_loot.retire_claim(self.bridge, game, loot)
                    if self.last_game is game and self.stock_interaction_scope() == scope:
                        self.last_game = projected
                except (OSError, RuntimeError) as error:
                    self.control.event("native_world_loot_retirement_deferred", reason=str(error))
                if self.stock_interaction_scope() == scope:
                    if not applied:
                        self.guest_ui.queue_stock_inventory(self)
                    if cue:
                        game = self.last_game
                        heard = await self.pickup_playback.sync(self.bridge, self.control, game, cue, scope[1], scope[0])
                        if self.last_game is game and self.stock_interaction_scope() == scope:
                            self.last_game = heard
            return result
        if dropped := native_guest_drop_projection.target_parts(target):
            result = await self.stack_drop_projection.reclaim(self, operation, dropped)
            if self.stock_interaction_scope() == scope:
                self.guest_ui.queue_stock_inventory(self)
            return result
        if native_ladder.target_parts(target):
            return await native_ladder.report(self, scope, operation, target)
        if native_stock_door.target_actor(target):
            requested = target.removeprefix(native_stock_door.TARGET_PREFIX)
            if self.last_game.get(NATIVE_RESIDENT_GUEST_STATUS) is True:
                # These intents carry the desired hinge state. Reuse the operation
                # after link loss so the host can return the original settlement.
                return await self.request_resident_stock_outcome(
                    scope, self.last_game.get("save_scope"), native_stock_door.ACTION, operation, requested,
                    slots=contextlib.nullcontext(), retryable=_STOCK_OUTCOME_RETRY_REASONS)
            return await self.gameplay_action(native_stock_door.ACTION, operation, requested)
        if critter := native_critters.target_id(target):
            result = await self.gameplay_action(native_critters.ACTION, operation, critter)
            if self.stock_interaction_scope() == scope:
                self.guest_ui.queue_stock_inventory(self)
            return result
        if outcome := native_stock_switch.local_outcome(target):
            return await self.apply_stock_power_report(
                scope, operation, self.last_game.get("save_scope"), outcome, contextlib.nullcontext(),
                resident=self.last_game.get(NATIVE_RESIDENT_GUEST_STATUS) is True)
        if switch := native_stock_switch.input_target(target):
            action, actor = switch
            return await self.gameplay_action(action, operation, actor)
        if target in native_authored_pickup.SOURCES:
            async with self.stock_pickup_slots:
                if self.stock_interaction_scope() != scope:
                    raise ValueError("The stock pickup visit changed")
                return await self.gameplay_action(native_authored_pickup.ACTION, operation, target)
        action = (native_loose_pickup.CLAIM if native_loose_pickup.target_path(target)
                  else native_subway_valve.ACTIVATE if target == native_subway_valve.INPUT
                  else native_enemy_loot.CLAIM if native_enemy_shells.target_parts(target)
                  else "native-wipe-recover" if target else "interact")
        if action == native_subway_valve.ACTIVATE:
            target = self.zone_epoch
        if action != native_loose_pickup.CLAIM:
            return await self.gameplay_action(action, operation, target)
        async with self.stock_pickup_slots:
            if self.stock_interaction_scope() != scope:
                raise ValueError("The stock pickup visit changed")
            result = await self.gameplay_action(action, operation, target, defer_pickup_cue=True)
        claimed = result.get(native_loose_pickup.PROOF)
        inventory = result.pop(native_inventory_grant.PICKUP, None)
        cue = result.pop(native_pickup_audio.KEY, None)
        if self.stock_interaction_scope() != scope:
            return result
        projected, applied = None, False
        if isinstance(claimed, dict) and isinstance(inventory, dict):
            present = partial(self.loose_pickup_view.present_claim, self, scope, claimed)
            projected, applied = await self.guest_ui.present_pickup(self, scope, operation, claimed, inventory, present)
        if self.stock_interaction_scope() == scope and projected is None:
            await native_loose_pickup.refresh_claimed_stock_view(self, inventory_applied=applied)
        if cue and self.stock_interaction_scope() == scope:
            game = self.last_game
            heard = await self.pickup_playback.sync(self.bridge, self.control, game, cue, scope[1], scope[0])
            if self.last_game is game and self.stock_interaction_scope() == scope:
                self.last_game = heard
        return result

    async def run_weapon_cues(self) -> None:
        while not self.stopping:
            await self.transport.wait_weapon_shots()
            shots = self.transport.take_weapon_shots()
            visit = self.stock_interaction_scope()
            if shots and visit is not None:
                await self.weapon_shot_playback.sync(
                    self.bridge, self.control, self.last_game, shots, visit[1],
                    resident_session=visit[0] if self.bridge.resident_guest_native_status else None)

    async def run_stock_combat_inputs(self, ready: asyncio.Event | None = None) -> None:
        game, scope, pending_reload = self.last_game, None, None
        reload_ready = asyncio.Event() if ready is not None else None

        def capture() -> None:
            nonlocal game, scope, pending_reload
            game = self.bridge.snapshot() or self.last_game
            area = game.get("map")
            pawn = game.get("pawns", {}).get("local", {}).get("name")
            current = self.stock_interaction_scope()
            scope = current if current and game.get("state") == "connected" and current[2:] == (area, pawn) else None
            selection_key = ("native_guest_equipment_selection" if game.get(NATIVE_RESIDENT_GUEST_STATUS) is True
                             else "native_guest_primary_scope")
            selected = game.get(selection_key, {})
            weapon = selected.get("map"), selected.get("pawn"), selected.get("guid")
            if pending_reload and pending_reload[0] != (scope, weapon):
                pending_reload = None
            intent = self.bridge.take_guest_reload_input(area, pawn)
            if (scope and intent and intent["sequence"] > self.last_reload_intent
                    and (intent["map"], intent["pawn"], intent["guid"]) == weapon
                    and (pending_reload is None or intent["sequence"] > pending_reload[1]["sequence"])):
                pending_reload = (scope, weapon), intent
                if reload_ready is not None:
                    reload_ready.set()

        async def collect_reload() -> None:
            # The input ring expires unread edges. Keep polling while a shot or
            # its stock reload presentation is awaiting a reply.
            while not self.stopping:
                await self.wait_stock_input(ready, .02)
                capture()

        capture()
        collector = asyncio.create_task(collect_reload())
        try:
            while not self.stopping:
                if collector.done():
                    await collector
                initial_scope = scope
                if game.get(NATIVE_RESIDENT_GUEST_STATUS) is not True:
                    await self.service_primary_input(scope is not None, game)
                capture()
                if scope == initial_scope and scope is not None:
                    latest = game
                    if pending_reload:
                        _, intent = pending_reload
                        if intent["sequence"] >= latest.get("native_guest_reload_intent", {}).get("sequence", 0):
                            latest = {**latest, "native_guest_reload_intent": intent}
                    if (game.get(NATIVE_RESIDENT_GUEST_STATUS) is not True
                            or not (self.guest_personal_actions.inventory_pending
                                    or self.bridge.resident_personal_input_pending())):
                        await self.service_reload_input(True, latest)
                    if pending_reload and pending_reload[1]["sequence"] <= self.last_reload_intent:
                        pending_reload = None
                elif scope is None:
                    await self.service_reload_input(False, game)
                else:
                    self.tube_reload = None
                await self.wait_stock_input(reload_ready, .02)
        finally:
            collector.cancel()
            with contextlib.suppress(asyncio.CancelledError):
                await collector

    async def run(self) -> None:
        mailbox = self.bridge.local_bridge
        if mailbox is not None and self.bridge.resident_guest_native_status is True:
            stock_ready, combat_ready = asyncio.Event(), asyncio.Event()
            presentation_ready = asyncio.Event()
            # One native waiter wakes the FIFO readers and the presentation mailbox reader.
            async with mailbox.resident_crate_input_wake(stock_ready=stock_ready, combat_ready=combat_ready,
                                                        presentation_ready=presentation_ready) as crate_ready:
                if crate_ready is None:
                    await self._run_gameplay(None, None)
                else:
                    await self._run_gameplay(stock_ready, crate_ready, combat_ready, presentation_ready)
        else:
            await self._run_gameplay(None, None)

    async def _run_gameplay(self, stock_ready: asyncio.Event | None, crate_ready: asyncio.Event | None,
                            combat_ready: asyncio.Event | None = None,
                            presentation_ready: asyncio.Event | None = None) -> None:
        engine = self.bridge.process if isinstance(self.bridge.process, EmbeddedEngine) else None
        pause_exit = (native_session_exit.PauseExit(self.bridge, self.control, "guest", engine=engine)
                      if engine is not None and self.invite.get("native_zones") and self.bridge.local_bridge is not None
                      and self.bridge.local_bridge.has_pause_exit else None)
        workers = []

        def start_worker(name, job):
            workers.append(start_background_worker(self.control, "guest", name, job))

        # Stop all game-facing tasks before releasing their views. Each release
        # still runs if an earlier observer or inventory cleanup raises.
        async with contextlib.AsyncExitStack() as cleanup:
            cleanup.callback(self.prop_carry.close)
            if self.mindcore_carry:
                cleanup.callback(self.mindcore_carry.close)
            if pause_exit is not None:
                cleanup.callback(pause_exit.close)
            for view in (self.guest_grants, self.guest_reputation, self.guest_quest_rewards, self.guest_wallet,
                         self.guest_ui, self.sewer_view, self.resident_barter_view, self.shop_view, self.trade_presence,
                         self.wire_board,
                         self.cooked_meals,
                         self.resident_bags, self.guest_inventory_bootstrap, self.projectile_prop_acks, self.hurt_playback,
                         self.stock_explosion_playback,
                         self.guest_personal_actions):
                if view is not None:
                    cleanup.push_async_callback(view.close)
            cleanup.push_async_callback(self.cancel_stock_inventory)
            cleanup.push_async_callback(self.resident_audio.close)
            cleanup.push_async_callback(self.resident_party.close)
            cleanup.push_async_callback(self.cancel_resident_world_view)
            cleanup.push_async_callback(self.cancel_gameplay_snapshot)
            cleanup.callback(self.update_map_package_check, None)
            cleanup.push_async_callback(stop_background_workers, workers)
            cleanup.callback(self._cancel_gameplay_change_wakeup)

            transport = self.transport
            linked = isinstance(transport, link.ClientLink)
            if linked:
                cleanup.callback(transport.set_drop_pose_handler, None)
                cleanup.callback(transport.set_gameplay_change_handler, None)
                transport.set_gameplay_change_handler(self.wake_for_gameplay_change)
                transport.set_drop_pose_handler(self.world_loot_wake.set)

            native = self.bridge.resident_guest_native_status
            if self.guest_held_input:
                start_worker("held-input", self.guest_held_input.run())
            if native:
                if linked and resident_avatar_motion.enabled(self.bridge):
                    start_worker("avatar-pose", resident_avatar_motion.follow(self))
                if linked:
                    start_worker("weapon-cue-capture", native_weapon_fire_view.relay_resident_guest(self, presentation_ready))
            else:
                if native_avatar_lean.enabled(self.bridge):
                    start_worker("avatar-lean", native_avatar_lean.follow(self))
                if native_footsteps.enabled(self.bridge):
                    start_worker("footsteps", native_footsteps.follow(self))
            if self.bridge.local_bridge is not None:
                start_worker("stock-interaction", self.run_stock_interactions(stock_ready))
                if self.invite.get("native_loot_input"):
                    start_worker("stock-crate", self._run_stock_crates(crate_ready))
                    if native is not True:
                        start_worker("crate-lid", self.crate_lids.run(self))
                if self.guest_primary_input or native is True:
                    start_worker("stock-combat", self.run_stock_combat_inputs(combat_ready))
                start_worker("weapon-cue-playback", self.run_weapon_cues())
                start_worker("world-loot", self.run_world_loot())
            if self.prop_carry.has_local_pose_stream:
                start_worker("prop-pose", self.prop_carry.stream_local_poses())
            await self.run_session(pause_exit=pause_exit)

    async def run_session(self, *, pause_exit=None) -> None:
        async def frozen_items(offset):
            return await self.gameplay_action("native-wipe-items", uuid.uuid4().hex, offset)

        async def retain(operation, choices):
            return await self.gameplay_action("keep", operation, None, retained=choices)

        while not self.stopping:
            if self.bridge.process.poll() is not None:
                raise RuntimeError(f"Client game exited with code {self.bridge.process.returncode}")
            state = self.bridge.snapshot()
            if state is not None:
                self.last_game = self.world_loot.with_resident_readbacks(state, self.host_session, self.zone_epoch)
            await self.service_requests()
            if self.stopping or self.check_host_end() or self.check_host_unreachable():
                break
            if self.transport.connected:
                await self.refresh_gameplay(project=False, wait=False)
            else:
                self.update_map_package_check(None)
                await self.cancel_gameplay_snapshot()
                await self.stock_explosion_playback.close()
                if pause_exit is not None:
                    await pause_exit.poll(self.reconnect_pause_scope(), self.leave_reconnecting)
            if self.stopping:
                break
            repair_needed = (not self.transport.connected or self.needs_travel
                             or self.last_game.get("state") in {"disconnected", "ready"})
            if self.stock_inventory_job is not None and self.stock_inventory_job[0] != self.stock_interaction_scope():
                await self.cancel_stock_inventory()
            if (not self.stopping and not self.suspended and repair_needed
                    and (not self.server_transitioning or not self.transport.connected)
                    and time.monotonic() >= self.next_retry):
                try:
                    await self.recover()
                except native_zone_rejoin.InitialEntryFailed:
                    raise
                except (OSError, RuntimeError) as error:
                    if isinstance(error, JoinRefused) and error.reason in HOST_MAP_REFUSALS:
                        raise
                    self.control.event("reconnect_retry", error_type=type(error).__name__, reason=str(error)[:200])
                    self.next_retry = time.monotonic() + self.auto_delay
            if self.stopping:
                break
            active = (self.transport.connected and self.last_game.get("state") == "connected"
                      and not self.last_game.get("native_guest_binding_pending")
                      and not self.needs_travel and not self.server_transitioning)
            await self.guest_inventory_bootstrap.sync(self)
            inventory_ready = self.guest_inventory_bootstrap.ready(self)
            if self.last_game.get(NATIVE_RESIDENT_GUEST_STATUS) is True:
                await self.resident_bags.sync(self)
            if self.bridge.local_bridge is not None:
                self.world_loot_wake.set()
            else:
                await self.project_world_loot()
            personal_pending = await self.guest_personal_actions.poll(self, active and inventory_ready)
            await self.projectile_prop_acks.sync(self, active and inventory_ready)
            if (not await self.cooked_meals.sync(self, active)
                    and not self.bridge.resident_personal_input_pending()
                    and self.guest_personal_actions.can_project_health(self.gameplay.get(native_guest_ui.HEALTH))):
                await self.guest_ui.sync_health(self, active, meal_sequence=self.cooked_meals.last_sequence,
                                                vitals_use_sequence=self.guest_personal_actions.last_vitals_use)
            fresh = active and self.last_game.get("map") == self.expected_zone and time.monotonic() - self.gameplay_seen < 2
            resident = self.last_game.get(NATIVE_RESIDENT_GUEST_STATUS) is True
            victim_visit = self.stock_interaction_scope() if fresh and resident else None
            await self.hurt_playback.poll_resident(self, victim_visit)
            if fresh and not resident:
                self.last_game = await self.hurt_playback.sync(
                    self.bridge, self.control, self.last_game, self.gameplay.get(native_damage_feedback.KEY), self.zone_epoch)
            if self.bridge.local_bridge is None:
                shots = self.transport.take_weapon_shots()
                if active and shots and self.last_game.get("map") == self.expected_zone:
                    self.last_game = await self.weapon_shot_playback.sync(
                        self.bridge, self.control, self.last_game, shots, self.zone_epoch)
            await native_guest_weapon.service_fire_modes(self, active)
            if pause_exit is not None and self.transport.connected:
                pawn = self.last_game.get("pawns", {}).get("local", {}).get("name")
                can_leave = (active and self.transport.game_access and self.host_session and self.zone_epoch
                             and pawn and self.expected_zone == self.last_game.get("map")
                             and time.monotonic() - self.gameplay_seen < 2 and not self.gameplay.get("wipe"))
                scope = (self.control.generation, self.host_session, self.zone_epoch, pawn) if can_leave else None
                await pause_exit.poll(scope, self.leave_session)
                if self.stopping:
                    break
            # The held-item report or shot can already refer to a newly moved slot.
            if not await self.poll_stock_inventory(active, previews_only=True):
                await native_guest_weapon.service_equipment_selection(
                    self, active and inventory_ready, pending_actions=self.guest_personal_actions if personal_pending else None)
            if self.mindcore_carry:
                await self.mindcore_carry.poll(active)
            await self.resident_tape.poll(active and inventory_ready)
            await self.resident_scientist.poll(active and inventory_ready)
            await self.board_inventory.poll(active and inventory_ready)
            await self.resident_package_delivery.poll(self, active and inventory_ready)
            self.prop_carry.poll(active)
            await self.sync_primary_scope(active)
            if (self.bridge.local_bridge is None
                    or not self.guest_primary_input and self.bridge.resident_guest_native_status is not True):
                await self.service_primary_input(active, self.last_game)
                await self.service_reload_input(active)
            if self.bridge.local_bridge is None:
                scope = self.stock_interaction_scope()
                await self.service_crate_interaction(scope)
                for operation, target in self.bridge.interactions():
                    if scope is None or self.stock_interaction_scope() != scope:
                        break
                    await self.dispatch_stock_interaction(scope, operation, target)
            flashlight = (self.gameplay.get(native_flashlight.KEY)
                          if active and self.transport.game_access and time.monotonic() - self.gameplay_seen < 3 else None)
            with contextlib.suppress(OSError, RuntimeError):
                self.last_game = await native_flashlight.project(self.bridge, self.last_game, flashlight, self.zone_epoch)
            with contextlib.suppress(OSError, RuntimeError, TimeoutError):
                peer_beams = (self.gameplay.get(native_flashlight.GUEST_BEAMS)
                              if active and self.transport.game_access and time.monotonic() - self.gameplay_seen < 1.5 else None)
                self.last_game = await native_flashlight.project_peers(self.bridge, self.last_game, peer_beams, self.zone_epoch)
            await self.service_broker_input(active)
            if self.wire_board:
                resident = self.last_game.get(NATIVE_RESIDENT_GUEST_STATUS) is True
                epoch = f"{self.host_session}:{self.zone_epoch}" if self.host_session and self.zone_epoch else None
                current = active and not self.stopping and epoch and time.monotonic() - self.gameplay_seen < 2
                if resident:
                    await self.wire_board.poll_guest(self, current)
                else:
                    self.last_game = await self.wire_board.sync(
                        self.last_game, epoch, current, self.gameplay_action, visit=self.zone_epoch,
                    )
                notes_pending = any(record.journal_note for record in self.guest_personal_actions.pending)
                if current and resident and not notes_pending:
                    await self.stock_quest_journal.refresh(self)
            if self.dialogue_view:
                current = active and not self.stopping and self.host_session and self.zone_epoch and time.monotonic() - self.gameplay_seen < 2
                epoch = f"{self.host_session}:{self.zone_epoch}"
                self.last_game = await self.dialogue_view.sync(self.last_game, epoch, current, self.gameplay_action)
            await self.guest_wallet.sync(self)
            resident_guest = self.last_game.get(NATIVE_RESIDENT_GUEST_STATUS) is True
            await self.guest_reputation.sync(self, active and resident_guest)
            if resident_guest:
                await self.guest_quest_rewards.sync(self, active)
            await self.guest_grants.sync(self)
            if self.resident_barter_view and self.last_game.get("native_resident_guest_status"):
                barter_events = self.bridge.resident_barter_events()
                if confirmation := self.last_game.get(native_resident_barter_guest.CONFIRM_ROW):
                    barter_events.append(confirmation)
                await self.resident_barter_view.sync(self, active and not self.stopping, barter_events)
            elif self.npc_barter_view:
                await self.npc_barter_view.sync(self, active and not self.stopping and time.monotonic() - self.gameplay_seen < 2)
            if self.trade_presence is not None and active and resident_guest and not self.stopping:
                visit = self.stock_interaction_scope()
                if visit is not None:
                    settling = (self.shop_view.pending_window(self, visit),
                                self.resident_barter_view.pending_window(visit))
                    self.trade_presence.poll(self, visit, settling)
            if active and resident_guest and self.last_game.get("map") == native_resident_sewer.CISTERN:
                await self.sewer_view.sync(self, self.bridge.resident_sewer_events())
            if self.mosby_station:
                current = active and not self.stopping and self.host_session and self.zone_epoch and time.monotonic() - self.gameplay_seen < 2
                epoch = f"{self.host_session}:{self.zone_epoch}"
                if self.last_game.get("map") == native_mindcore.MAP:
                    current = current and self.mindcore_stage_ready(2)
                self.last_game = await self.mosby_station.sync(self.last_game, epoch, current, self.gameplay_action)
            if self.mindcore_view:
                epoch = f"{self.host_session}:{self.zone_epoch}"
                self.last_game = await self.mindcore_view.sync(
                    self.last_game, epoch, active and self.mindcore_stage_ready(), self.gameplay_action,
                )
            if self.wipe_view:
                draft = self.gameplay.get("wipe") if active and time.monotonic() - self.gameplay_seen < 2 else None
                self.last_game = await self.wipe_view.sync(self.last_game, draft, frozen_items, retain)
            await self.poll_stock_inventory(active)
            if self.departure_offer:
                self.acknowledge_departure_reports(active and inventory_ready)
            barter_view = self.last_game.get(native_npc_barter.VIEW, {})
            if self.stock_inventory_job is None:
                if (barter_view.get("state") in ("opening", "ready", "confirming")
                        or self.last_game.get(native_resident_barter_guest.SESSION)):
                    await self.guest_ui.close()
                else:
                    await self.guest_ui.sync(self, active)
            await native_stash.service_view(self, active)
            await native_flare.service_input(self, active)
            world_version = self.last_game.get(native_world_loot.CAPABILITY, 0)
            world_items = world_version >= 1
            # Resident sessions project drops with world_loot.sync even without
            # the legacy world-version flag. Do not also queue a Lua projection.
            if not resident_guest and world_version < native_world_loot.SHARED_PICKUPS_VERSION:
                try:
                    await self.stack_drop_projection.sync(self, active)
                except (OSError, RuntimeError) as error:
                    reason = str(error)
                    if self.stack_drop_projection.last_error != reason:
                        self.stack_drop_projection.last_error = reason
                        self.control.event("stock_drop_projection_unavailable", reason=reason)
            if self.shop_view:
                await self.shop_view.poll(self, active)
            frame = (self.gameplay.get(native_enemy_shells.FRAME_KEY) if active and self.transport.game_access
                     and self.expected_zone in native_enemy_loot.BY_MAP and time.monotonic() - self.gameplay_seen < 2 else None)
            with contextlib.suppress(OSError, RuntimeError):
                self.last_game = await self.enemy_shell_view.sync(
                    self.bridge, self.last_game, "connected", self.zone_epoch, frame, present=not world_items,
                )
            if not active and self.last_game.get("native_bag_projection", {}).get("count"):
                with contextlib.suppress(OSError, RuntimeError):
                    self.last_game = await self.bridge.command("native-bag-projection-clear", timeout=2)
                    self.bag_projection_key = None
            if self.transport.connected and not self.stopping:
                await self.project_gameplay()
            self.publish_gameplay_status(active)
            await self.bridge.wait_for_interaction(
                .25, wake_if=lambda: self.gameplay_snapshot_ready() or self.gameplay_change_ready()
                or (self.bridge.local_bridge is None and self.transport.weapon_shots_ready())
                or self.transport.loot_motion_ready()
                or (self.stock_inventory_job is None and self.guest_ui.stock_refresh_ready(self)), guest=True)

    def publish_gameplay_status(self, active: bool) -> None:
        fresh = active and time.monotonic() - self.gameplay_seen < 3
        linked = self.transport.connected
        if not self.control.gameplay_status_due(self.stopping, active, fresh, linked, self.suspended,
                                                self.host_session, self.zone_epoch, self.last_game.get("map")):
            return
        self.control.status(active=not self.stopping, role="client",
                            state="connected" if active else "reconnecting",
                            link_connected=linked, reconnect_suspended=self.suspended,
                            unreal_local_port=self.transport.unreal_local_port,
                            transport=self.transport.statistics() if isinstance(self.transport, link.ClientLink) else {},
                            local_status_source=self.bridge.status_source,
                            local_bridge="memory" if self.bridge.local_bridge is not None else "file",
                            character_id=self.invite["character_id"], host_session=self.host_session,
                            game=self.last_game, gameplay=self.gameplay, gameplay_fresh=fresh,
                            personal_reports=self.guest_personal_actions.progress(),
                            zone_epoch=self.zone_epoch)


def guest_engine_options(work: Path, invite: dict, *, native_zones: bool = False,
                         native_zone_walls: bool = False, guest_reload_input: bool = False,
                         guest_inventory_view: bool = False, guest_primary_input: bool = False) -> dict:
    """Resolve the staged guest's startup options from the exact authenticated invitation."""
    native_zones = native_zones or invite.get("native_zones", False)
    native_zone_walls = native_zone_walls or invite.get("native_zone_walls", False)
    lua_free = lua_free_native_stage(work)
    if lua_free and native_zones:
        guest_reload_input = guest_inventory_view = True
    if invite.get("native_guest_controls"):
        if not staged_guest_controls(work):
            raise ValueError("Restage the native client for the host's stock inventory, primary, and reload controls")
        guest_reload_input = guest_inventory_view = guest_primary_input = True
    expanded_zones = invite.get("expanded_zones", False)
    native_loot_input = invite.get("native_loot_input", False)
    broker_input = invite.get("native_broker_input", False)
    mosby_station_enabled = invite.get("native_mosby_station", False)
    mindcore_view_enabled = invite.get("native_mindcore_view", False)
    wipe_view_enabled = invite.get("native_wipe_view", False)
    if wipe_view_enabled and not staged_script(work, "native_wipe_view.lua"):
        raise ValueError("Restage the native client for stock wipe item selection")
    if broker_input and not staged_script(work, "native_broker_input.lua"):
        raise ValueError("Restage the native client for stock Broker station interaction")
    if invite.get("native_wire_board") and not (lua_free or staged_script(work, "native_wire_board.lua")):
        raise ValueError("Restage the native client for stock bounty board interactions")
    if mosby_station_enabled and not staged_script(work, "native_mosby_station_view.lua"):
        raise ValueError("Restage the native client for stock Stone Maze station interaction")
    if mindcore_view_enabled and not (native_zones and expanded_zones
                                      and staged_script(work, "native_mindcore_view.lua", "SilverfishSetNativeMindCoreInput")):
        raise ValueError("Restage the native client for the stock MindCore interaction")
    if invite.get("native_dialogue_shopkeep") and not staged_script(work, "native_dialogue_shopkeep.lua", "ShopKeep_Shop"):
        raise ValueError("Restage the native client for the stock ShopKeep counter dialogue")
    if invite.get("native_dialogue_mama") and not staged_script(work, "native_dialogue_mama.lua", "Trade_Mamma"):
        raise ValueError("Restage the native client for Mama's stock Borough dialogue")
    if invite.get("native_dialogue_sewer") and not staged_script(work, "native_dialogue_sewer.lua", "Trade_Sewer"):
        raise ValueError("Restage the native client for the Sewer Thing's stock dialogue")
    if invite.get("native_guest_mre") and not staged_script(work, "native_guest_mre.lua", "SilverfishUseNativeGuestMeal"):
        raise ValueError("Restage the native client for stock guest MRE use")
    if native_loot_input and not (lua_free or staged_script(work, "native_loot_crate_input.lua")):
        raise ValueError("Restage the native client for stock crate interaction")
    if guest_primary_input and not staged_script(work, "native_guest_primary_input.lua"):
        raise ValueError("Restage the native client to route stock primary attack input")
    guest_held_fire = invite.get("native_guest_held_fire", False)
    if guest_held_fire and not staged_script(work, "native_guest_primary_input.lua", "native-guest-held-fire-intent"):
        raise ValueError("Restage the current native client for stock held fire")
    if expanded_zones and not (native_zones and (lua_free or staged_script(work, "authored_zone_maps.lua")
                               and (not native_zone_walls or staged_script(work, "authored_wall_routes.lua")))):
        raise ValueError("Restage the current mod to join the host's expanded stock routes")
    return dict(native_zones=native_zones, native_zone_walls=native_zone_walls, expanded_zones=expanded_zones,
                guest_reload_input=guest_reload_input, guest_inventory_view=guest_inventory_view,
                native_shop_view=invite.get("native_shop_view", False), guest_primary_input=guest_primary_input,
                native_loot_input=native_loot_input, broker_input=broker_input, native_wipe_view=wipe_view_enabled,
                guest_clock=native_zones and (lua_free or staged_script(work, "native_guest_clock.lua")),
                guest_held_fire=guest_held_fire,
                native_mosby_station=mosby_station_enabled, native_mindcore_view=mindcore_view_enabled,
                guest_mre=invite.get("native_guest_mre", False))


def unified_host_options(work: Path) -> dict:
    """Select qualified features for a campaign opened from the in-game title."""
    if lua_free_native_stage(work):
        return MENU_HOST_OPTIONS | dict(native_shop_view=True, guest_regen=False,
                                        guest_sickness=False, guest_mre=False, guest_held_fire=False)
    return MENU_HOST_OPTIONS | {
        "native_shop_view": staged_script(work, "native_shop_view.lua"),
        "guest_regen": staged_script(work, "native_guest_regen.lua"),
        "guest_sickness": staged_script(work, "native_guest_sickness.lua"),
        "guest_mre": staged_script(work, "native_guest_mre.lua", "SilverfishUseNativeGuestMeal"),
        "guest_held_fire": staged_guest_controls(work) and _staged_held_fire(work),
        "native_dead_bridge_enemy_loot": (native_death_backend(work) == "cpp"
                                         and staged_script(work, "native_loot_crate_input.lua") and _staged_cqc_loot(work)),
    }


def unified_title_options(work: Path, *, host_options: dict | None = None) -> dict:
    """Start the standard native menu capabilities for either role in one process."""
    stage = _host_stage_options(work, True, True)
    if host_options is None:
        host_options = unified_host_options(work)
    guest = guest_engine_options(work, {
        "native_zones": True, "native_zone_walls": True, "expanded_zones": host_options["expanded_zones"],
        "native_guest_controls": staged_guest_controls(work),
        "native_shop_view": host_options["native_shop_view"],
        "native_guest_held_fire": host_options["guest_held_fire"],
        "native_guest_mre": host_options["guest_mre"],
        "native_wipe_view": stage["native_wipe_view"], "native_loot_input": stage["native_loot_input"],
        "native_broker_input": staged_script(work, "native_broker_input.lua"),
        "native_mosby_station": staged_script(work, "native_mosby_station_view.lua"),
        "native_mindcore_view": staged_script(work, "native_mindcore_view.lua", "SilverfishSetNativeMindCoreInput"),
    })
    return guest | host_options | stage | {
        "host_dig_live": staged_script(work, "native_host_dig_live.lua", "SilverfishRenewNativeHostDigScope"),
    }


async def join_game(work: Path, directory: Path, invitation: Path | direct_ip.Connection, headless: bool,
                    character_id: str | None = None, *, native_zones: bool = False,
                    native_zone_walls: bool = False, guest_reload_input: bool = False,
                    guest_inventory_view: bool = False, guest_primary_input: bool = False,
                    embedded_engine: bool = False, resident_engine: EmbeddedEngine | None = None,
                    host_route_closed: Callable[[], bool] | None = None) -> str | None:
    """Run the guest session and return its stop reason after cleanup."""
    if resident_engine is not None and (embedded_engine or resident_engine.internal_port is not None
                                        or resident_engine.session_directory != directory):
        raise ValueError("The resident title does not own this guest profile")
    build = staged_build(work)
    if isinstance(invitation, direct_ip.Connection):
        invite = validate_invite(invitation.session(character_id), build)
    else:
        invite = load_invite(invitation, build)
    game_options = guest_engine_options(work, invite, native_zones=native_zones, native_zone_walls=native_zone_walls,
                                        guest_reload_input=guest_reload_input, guest_inventory_view=guest_inventory_view,
                                        guest_primary_input=guest_primary_input)
    if character_id is not None:
        try:
            if str(uuid.UUID(character_id)) != character_id:
                raise ValueError
        except ValueError:
            raise ValueError("Supply a character ID from the host catalog") from None
        invite["character_id"] = character_id
    with Control(directory / "run", resident=resident_engine is not None and not headless) as control:
        process = transport = embedded = client = None
        result = "stopped"
        cleanup_failed = False
        try:
            control.status(active=True, role="client", state="starting")
            if embedded_engine or resident_engine is not None:
                embedded = resident_engine or await _acquire_embedded_game(
                    work, directory, "client", headless, None, game_options)
                process, bridge = embedded, embedded.bridge
                embedded.attach_local_bridge()
                if getattr(bridge, "resident_guest_native_status", False) is True:
                    if not invite.get("native_zones"):
                        raise RuntimeError("The native guest bridge requires an authenticated campaign visit")
                else:
                    bridge.resident_guest_lifecycle = resident_engine is not None and game_options["native_zones"]
                await embedded.select_save_scope(
                    native_host_save.SaveScope(embedded.profile, uuid.UUID(invite["character_id"]).hex))
                transport = await link.start_client(game_pid=process.pid if resident_engine is not None else None)
            else:
                transport = await link.start_client()
                bridge_directory = directory / "run" / "game-bridge" / uuid.uuid4().hex
                process = launch(work, directory / "game-user", bridge_directory, headless, **game_options)
                bridge = Bridge(bridge_directory, process)
                if game_options["guest_inventory_view"]:
                    await bridge.wait_for(lambda state: state["state"] == "ready")
                    await select_save_scope(bridge, native_host_save.SaveScope(
                        directory / "game-user", uuid.UUID(invite["character_id"]).hex))
            maps = PLAYTEST_MAPS | AUTHORED_MAPS if game_options["native_zones"] and qualified_authored_routes(work) else PLAYTEST_MAPS
            if game_options["expanded_zones"]:
                maps |= EXPANDED_MAPS
            client = Client(control, transport, invite, bridge, allowed_maps=maps,
                            guest_primary_input=game_options["guest_primary_input"], guest_clock=game_options["guest_clock"],
                            dynamic_maps=game_options["expanded_zones"], host_route_closed=host_route_closed)
            await bridge.wait_for(lambda state: state["state"] == "ready")
            await client.connect(queue=True)
            # Admission is complete. Give stock loading its own startup progress boundary.
            control.status(active=True, role="client", state="starting", character_id=invite["character_id"])
            try:
                await client.open_game_link()
            except TimeoutError:
                if process.poll() is not None:
                    raise
                control.event("client_initial_game_join_retry", character_id=invite["character_id"])
            if game_options["native_shop_view"] or game_options["broker_input"] or client.wire_board:
                heartbeat = asyncio.create_task(client.renew_native_interactions())
                try:
                    await client.run()
                finally:
                    heartbeat.cancel()
                    with contextlib.suppress(asyncio.CancelledError):
                        await heartbeat
            else:
                await client.run()
        except (Exception, asyncio.CancelledError) as error:
            result = "stopped" if isinstance(error, asyncio.CancelledError) else "failed"
            reason = client.session_stop_reason if client else None
            refusal = {"admission_reason": error.reason} if isinstance(error, JoinRefused) else {}
            report_fault(control, "client_stopping", error, outcome=result,
                         reason=reason or ("client_cancelled" if result == "stopped" else "client_session_failed"), **refusal)
            raise
        finally:
            reason = client.session_stop_reason if client else None
            try:
                if reason == "guest_left" and embedded is None:
                    try:
                        await client.leave_for_rejoin(client.last_game)
                    except (OSError, RuntimeError, TimeoutError) as error:
                        control.event("guest_native_leave_incomplete", reason=str(error))
                await _stop_session_game(transport, process, embedded, guest_left=reason == "guest_left")
            except (Exception, asyncio.CancelledError) as error:
                result = "failed"
                cleanup_failed = True
                report_fault(control, "client_cleanup_failed", error, reason="client_cleanup_failed")
                raise
            finally:
                control.status(active=False, role="client", state=result, character_id=invite["character_id"],
                               stop_reason=reason, cleanup_failed=cleanup_failed)
        return reason

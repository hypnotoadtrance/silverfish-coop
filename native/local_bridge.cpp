#include "local_bridge.hpp"
#include "steam_frame_timing.hpp"
#include "anomaly_fields.hpp"
#include "black_stone.hpp"
#include "campaign_npc.hpp"
#include "content_paths.hpp"
#include "dream_travel.hpp"
#include "finite_shop.hpp"
#include "flood_jammer.hpp"
#include "lenny_quest.hpp"
#include "guest_clock.hpp"
#include "guest_consumable.hpp"
#include "guest_health.hpp"
#include "guest_hurt.hpp"
#include "player_callouts.hpp"
#include "resident_avatar_appearance.hpp"
#include "resident_avatar_equipment.hpp"
#include "resident_avatar_motion.hpp"
#include "resident_avatar_view.hpp"
#include "guest_drop_projection.hpp"
#include "authored_pickup.hpp"
#include "resident_critter.hpp"
#include "guest_item.hpp"
#include "guest_join.hpp"
#include "guest_lightning.hpp"
#include "guest_movement.hpp"
#include "guest_melee.hpp"
#include "guest_primary_input.hpp"
#include "guest_reload_input.hpp"
#include "guest_reload_view.hpp"
#include "guest_sickness.hpp"
#include "guest_storm_ambience.hpp"
#include "guest_world_view.hpp"
#include "host_dig.hpp"
#include "host_guest_save.hpp"
#include "interaction_input.hpp"
#include "inventory_view.hpp"
#include "local_catalog_ticket.hpp"
#include "loot_crate_input.hpp"
#include "loot_escrow.hpp"
#include "resident_mushrooms.hpp"
#include "mindcore.hpp"
#include "mindcore_carry.hpp"
#include "mosby_station_input.hpp"
#include "npc_barter_view.hpp"
#include "nothing_return.hpp"
#include "kill_volume.hpp"
#include "host_resume.hpp"
#include "host_travel.hpp"
#include "host_weather.hpp"
#include "save_scope.hpp"
#include "resident_barter.hpp"
#include "stock_trade_menu.hpp"
#include "resident_sewer.hpp"
#include "resident_wallet.hpp"
#include "campaign_escape.hpp"
#include "resident_cash_popup.hpp"
#include "resident_crate_input_wake.hpp"
#include "session_exit_input.hpp"
#include "shop_view.hpp"
#include "session_observation.hpp"
#include "title_startup.hpp"
#include "title_menu.hpp"
#include "title_surface.hpp"
#include "stock_creator.hpp"
#include "stock_creator_fixture.hpp"
#include "stock_board_contract.hpp"
#include "broker_input.hpp"
#include "stock_board_view.hpp"
#include "stock_door.hpp"
#include "stock_footsteps.hpp"
#include "stock_power.hpp"
#include "datasilo_lift.hpp"
#include "stock_quest_journal.hpp"
#include "stock_prop_motion.hpp"
#include "stock_guest_prop_carry.hpp"
#include "stock_guest_profile.hpp"
#include "native_death.hpp"
#include "resident_party_view.hpp"
#include "inventory_wipe.hpp"
#include "bag_projection.hpp"
#include "resident_wipe_inventory.hpp"
#include "stock_host_guest_prop.hpp"
#include "stock_reputation.hpp"
#include "stock_rest.hpp"
#include "transport_items.hpp"
#include "stock_enemy_drops.hpp"
#include "shared_loot.hpp"
#include "world_path.hpp"
#include "world_scene.hpp"
#include "weather_reflection.hpp"
#include "zone_exit.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cctype>
#include <clocale>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <deque>
#include <exception>
#include <functional>
#include <iterator>
#include <limits>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <LuaMadeSimple/LuaMadeSimple.hpp>
#include <LuaType/LuaAActor.hpp>
#include <LuaType/LuaUObject.hpp>
#include <LuaType/LuaUWorld.hpp>
#include <Unreal/AActor.hpp>
#include <Unreal/FWeakObjectPtr.hpp>
#include <Unreal/GameplayStatics.hpp>
#include <Unreal/CoreUObject/UObject/UnrealType.hpp>
#include <Unreal/Hooks/Hooks.hpp>
#include <Unreal/UObject.hpp>
#include <Unreal/UObjectHashTables.hpp>
#include <Unreal/UnrealInitializer.hpp>
#include <Unreal/World.hpp>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#ifdef SILVERFISH_PRIVATE_BLUEPRINT_TIMING
#include "../tests/fixtures/native_blueprint_dispatch_timing.hpp"
#endif
#ifdef SILVERFISH_PRIVATE_NATURAL_GC
#include "../tests/fixtures/native_stock_collection_witness.hpp"
#endif
#ifdef SILVERFISH_PRIVATE_CRATE_INPUT_TIMING
#include "../tests/fixtures/native_stock_crate_input_timing.hpp"
#endif

namespace silverfish::local_bridge
{
    static bool queue_input_record(std::string record, std::size_t crate_press_size, bool* crate_outcome_queued
#ifdef SILVERFISH_PRIVATE_CRATE_INPUT_TIMING
        , std::uint64_t crate_sequence = 0
#endif
        );
}

namespace
{
    using Lua = RC::LuaMadeSimple::Lua;
    namespace Hooks = RC::Unreal::Hook;
    constexpr std::uint32_t command_limit = 32 * 1024;
    constexpr std::uint32_t reply_limit = 2 * 1024 * 1024;
    // Match the ctypes reader buffer in tools/silverfish/local_bridge.py.
    constexpr std::uint32_t input_limit = 1536;
    constexpr std::uint32_t crate_outcome_input_limit = 4096;
    constexpr std::uint32_t resident_item_use_limit = 32 * 1024;
    constexpr std::uint32_t resident_drop_input_limit = 10496;
    constexpr std::size_t resident_container_body_limit = 31'600;
    constexpr std::string_view resident_cooked_meal_action = "native-resident-cooked-meal";
    constexpr std::string_view resident_personal_consumable_action = "native-resident-personal-consumable";
    constexpr std::string_view resident_personal_consumable_recover = "native-resident-personal-consumable-recover";
    constexpr std::string_view resident_passive_tick_action = "native-resident-passive-tick";
    constexpr std::string_view resident_personal_consumable_input = "native-resident-personal-consumable\t";
    constexpr std::string_view resident_combat_read_suffix = "-recover";
    constexpr std::string_view combat_receipt_unavailable = "native_weapon_shot_reply_unavailable";
    constexpr std::string_view resident_melee_action = "native-resident-melee-contact";
    constexpr std::size_t resident_melee_body_limit = 1280;
    constexpr std::size_t resident_melee_frame_limit = resident_melee_body_limit + 1024;
    namespace melee = silverfish::native_guest_melee;
    constexpr std::size_t input_capacity = 64;
    constexpr std::uint32_t prop_poses_limit = 4 * 400;
    constexpr std::uint32_t avatar_poses_limit = 512;
    constexpr std::uint32_t resident_avatar_poses_limit = 1024;
    constexpr std::uint32_t local_prop_pose_limit = 768;
    constexpr std::uint32_t stock_loot_motion_limit = 64 * 1024;
    constexpr std::uint32_t remote_footsteps_limit = 2048;
    constexpr std::size_t resident_footstep_frames_limit = 8;
    constexpr std::string_view resident_steps_tag = "native-footsteps-v2";
    constexpr std::uint32_t weapon_cues_limit = 16 * 1024;
    constexpr std::size_t weapon_cue_capacity = 36;
    constexpr std::size_t weapon_cue_limit = 1024;
    constexpr std::size_t weapon_cue_area_limit = 160;
    constexpr std::int64_t weapon_cue_ttl_ms = 250;
    constexpr std::uint32_t zone_roster_limit = 8192;
    constexpr std::uint32_t guest_interaction_features = 0x0f;
    constexpr std::uint32_t guest_interaction_area_limit = 160;
    constexpr std::uint32_t guest_interaction_pawn_limit = 512;
    constexpr std::size_t native_command_limit = 1536;
    constexpr std::size_t native_reload_command_limit = 16 * 1024;
    constexpr std::string_view guest_clock_action = "native-guest-clock-apply";
    constexpr std::string_view guest_clock_fixture_action = "native-guest-clock-fixture";
    constexpr std::string_view guest_health_action = "native-guest-health-project";
    constexpr std::string_view guest_reload_fixture_action = "native-guest-reload-input-fixture";
    constexpr std::string_view guest_reload_project_action = "native-guest-reload-project";
    constexpr std::string_view guest_world_view_action = "native-world-view-apply-local";
    constexpr std::string_view guest_lightning_action = "native-weather-lightning-play";
    constexpr std::string_view guest_siren_action = "native-weather-siren-play";
    constexpr std::string_view guest_storm_action = "native-weather-ambience-apply";
    constexpr std::string_view board_catalog_action = "native-board-contract-catalog";
    constexpr std::string_view board_contract_action = "native-board-contract";
    constexpr std::string_view broker_station_action = "native-resident-broker-station";
    constexpr std::string_view broker_offer_action = "native-resident-broker-offer";
    constexpr std::string_view board_open_action = "native-wire-board-stock-open";
    constexpr std::string_view board_result_action = "native-wire-board-stock-result";
    constexpr std::string_view quest_capture_action = "native-stock-quest-journal-capture";
    constexpr std::string_view quest_photo_action = "native-resident-stock-photo";
    constexpr std::string_view dialogue_turnin_action = "native-resident-dialogue-turnin";
    constexpr std::string_view quest_dialogue_action = "native-resident-stock-dialogue";
    constexpr std::string_view quest_project_action = "native-stock-quest-journal-project";
    constexpr std::string_view quest_xp_action = "native-resident-quest-xp";
    constexpr std::string_view quest_xp_projection_action = "native-resident-quest-xp-project";
    constexpr std::string_view rest_inspect_action = "native-resident-rest-inspect";
    constexpr std::string_view rest_apply_action = "native-resident-rest-apply";
    constexpr std::string_view wallet_sync_action = "native-resident-wallet-project";
    constexpr std::string_view wallet_report_action = "native-resident-wallet-report";
    constexpr std::string_view reputation_project_action = "native-resident-reputation-project";
    namespace reputation = silverfish::stock_reputation;
    constexpr std::size_t reputation_body_limit = reputation::max_flags * (reputation::max_name_bytes + 13 + 16);
    constexpr std::string_view shop_render_action = "native-shop-view-render-stock";
    constexpr std::string_view shop_refresh_action = "native-shop-view-refresh-stock";
    constexpr std::string_view shop_unavailable_action = "native-shop-view-unavailable";
    constexpr std::string_view shop_unload_finished_action = "native-shop-view-finish-unload";
    constexpr std::string_view shop_item_action = "native-resident-shop-item-project";
    constexpr std::string_view merchant_list_action = "native-finite-shop-list";
    constexpr std::string_view merchant_quote_action = "native-finite-shop-sale-quote";
    constexpr std::string_view merchant_sell_action = "native-finite-shop-sell";
    constexpr std::string_view merchant_buy_action = "native-finite-shop-buy";
    constexpr std::string_view merchant_buy_quantity_action = "native-finite-shop-buy-quantity";
    constexpr std::string_view merchant_recover_action = "native-finite-shop-recover";
    constexpr std::string_view take_ammo_host_action = "native-inventory-take-ammo";
    constexpr std::string_view take_ammo_guest_action = "native-resident-take-ammo-local";
    constexpr std::string_view guest_inventory_capture_action = "native-guest-inventory-bootstrap-capture";
    constexpr std::string_view guest_inventory_apply_action = "native-guest-inventory-bootstrap-apply";
    constexpr std::string_view host_capture_action = "native-host-save-capture";
    constexpr std::string_view typed_host_capture_action = "native-host-save-capture-typed";
    constexpr std::string_view host_guest_bind_action = "native-guest-bind-exact";
    constexpr std::string_view host_guest_retain_action = "native-guest-save-retain";
    constexpr std::string_view host_guest_capture_action = "native-guest-save-capture";
    constexpr std::string_view host_guest_capture_retained_action = "native-guest-save-capture-retained";
    constexpr std::string_view host_guest_release_retained_action = "native-guest-save-release-retained";

    enum class State { idle, queued, taken, running, replied, too_large };
    enum class NativeCommand
    {
        none, clock, clock_fixture, health, reload_fixture, reload_project, inventory_capture, inventory_apply,
        title_select, title_release, title_menu_fixture,
        host_resume, host_capture, host_zone, host_leave, guest_join, guest_rejoin, guest_leave,
        resident_guest_select, resident_guest_join, resident_guest_return, resident_guest_release,
        resident_guest_fade,
        resident_host_select, resident_host_resume, resident_host_return, resident_host_release, resident_host_friendly_fire,
        resident_host_creator_open, resident_host_creator_fixture, resident_host_capture,
        resident_host_travel, resident_host_travel_release, resident_host_recovery_travel, resident_host_scripted_travel,
        resident_host_dream_travel,
        resident_door_dispatch, resident_door_project, resident_door_preview_cancel, resident_lockpick, resident_lockpick_project,
        resident_equipment_select, resident_weapon_reload, resident_inventory_layout,
        resident_personal_consumable, resident_cooked_meal, resident_passive_tick,
        resident_weapon_shot, resident_weapon_contact, resident_weapon_prop_ack, resident_weapon_reload_result,
        resident_melee_contact, resident_dig_contact, resident_throwable,
        resident_power_report, resident_power_project, resident_power_release, resident_ladder_apply,
        resident_breakables_project, resident_acid_project, resident_fixed_project, resident_drum_fire_project,
        resident_mobile_canisters_project, resident_stock_explosion_play, resident_electrodes_project, resident_angler_project,
        resident_jammer_project, resident_runtime_walls_project,
        resident_prop_host, resident_prop_arm, resident_prop_refuse,
        resident_mindcore_carry, resident_mindcore_guest_lease,
        resident_scientist_progress,
        resident_tape_authority, resident_tape_project, resident_tape_notice, resident_cash_popup,
        resident_package_handoff, resident_sealed_package,
        resident_party_host, resident_party_guest, resident_party_markers, resident_hurt, resident_wipe_host, resident_wipe_guest,
        resident_bag_frame, resident_bag_claim, resident_bag_read, resident_bag_apply, resident_bag_receipt,
        resident_matrix_stock, resident_host_matrix_travel,
        campaign_map_package,
        resident_world_view, resident_lightning, resident_siren, resident_storm, resident_weapon_cues, resident_voice, resident_avatar,
        resident_board_catalog, resident_board_contract, resident_broker_station, resident_broker_offer, resident_board_view, resident_quest_capture,
        resident_quest_project, resident_quest_photo, resident_quest_dialogue, resident_dialogue_turnin, resident_quest_xp, resident_quest_xp_project,
        resident_shop_view, resident_shop_item, resident_merchant, resident_take_ammo_host, resident_take_ammo_guest,
        resident_wallet_sync, resident_wallet_report, resident_reputation_project, resident_barter_catalog, resident_barter_exchange, resident_barter_view,
        resident_sewer_host, resident_sewer_guest,
        resident_rest_inspect, resident_rest_apply,
        resident_crate_roll, resident_host_crate_open, resident_crate_adopt, resident_crate_claim, resident_crate_flush, resident_crate_release,
        resident_crate_project, resident_runtime_crate_retire, resident_crate_replenishment,
        resident_placed_claim, resident_placed_view, resident_placed_respawns, resident_drop_escrow,
        resident_transport_stock, resident_rest_travel,
        resident_cube_options, resident_dream_stock,
        resident_world_loot_frame, resident_world_loot_retire, resident_world_loot_claim,
        resident_world_loot_cancel_preview, resident_world_drop_release,
        host_guest_bind, host_guest_retain, host_guest_capture, host_guest_capture_retained, host_guest_release_retained,
        resident_escape
    };
    constexpr std::string_view breakables_action = "native-resident-breakables-project";
    constexpr std::string_view acid_action = "native-resident-acid-pools-project";
    constexpr std::string_view fixed_props_action = "native-resident-fixed-explosives-project";
    constexpr std::string_view drum_fire_action = "native-resident-drum-fire-project";
    constexpr std::string_view canisters_action = "native-resident-mobile-canisters-project";
    constexpr std::string_view stock_explosion_action = "native-resident-stock-explosion-play";
    constexpr std::string_view electrodes_action = "native-resident-electrodes-project";
    constexpr std::string_view angler_action = "native-resident-angler-project";
    constexpr std::string_view jammer_action = "native-resident-jammer-project";
    constexpr std::string_view runtime_walls_action = "native-runtime-exit-walls-project";
    constexpr std::string_view prop_action = "native-prop-carry";
    constexpr std::string_view prop_arm_action = "native-prop-carry-arm-filter";
    constexpr std::string_view prop_refuse_action = "native-prop-carry-refuse";
    constexpr std::size_t prop_handoff_fields = 24;
    constexpr std::string_view party_host_action = "native-resident-party-host-project";
    constexpr std::string_view party_guest_action = "native-resident-party-guest-project";
    constexpr std::string_view party_markers_action = "native-resident-party-markers";
    constexpr std::size_t party_projection_fields = 10;
    constexpr std::string_view wipe_host_action = "native-resident-wipe-host";
    constexpr std::string_view wipe_guest_action = "native-resident-wipe-guest";
    constexpr std::string_view bag_frame_action = "native-resident-bag-frame";
    constexpr std::string_view bag_claim_action = "native-resident-bag-claim";
    constexpr std::string_view bag_read_action = "native-resident-bag-read";
    constexpr std::string_view bag_apply_action = "native-resident-bag-apply";
    constexpr std::string_view bag_receipt_action = "native-resident-bag-receipt";
    constexpr std::string_view matrix_stock_action = "native-resident-matrix-stock";
    constexpr std::size_t matrix_body_limit = 256 * 1024;
    constexpr std::size_t wipe_fields = 10;
    namespace party_view = silverfish::native_resident_party_view;
    namespace death = silverfish::native_death;
    namespace guest_prop = silverfish::native_stock_guest_prop_carry;
    namespace host_prop = silverfish::native_stock_host_guest_prop;

    constexpr std::array resident_guest_actions{
        std::pair{"native-resident-guest-select", NativeCommand::resident_guest_select},
        std::pair{"native-resident-guest-join", NativeCommand::resident_guest_join},
        std::pair{"native-resident-guest-return", NativeCommand::resident_guest_return},
        std::pair{"native-resident-guest-release", NativeCommand::resident_guest_release},
        std::pair{"native-resident-guest-fade", NativeCommand::resident_guest_fade}
    };
    constexpr std::array resident_host_actions{
        std::pair{"native-resident-host-select", NativeCommand::resident_host_select},
        std::pair{"native-resident-host-resume", NativeCommand::resident_host_resume},
        std::pair{"native-resident-host-return", NativeCommand::resident_host_return},
        std::pair{"native-resident-host-release", NativeCommand::resident_host_release},
        std::pair{"native-resident-host-friendly-fire", NativeCommand::resident_host_friendly_fire},
        std::pair{"native-resident-host-creator-open", NativeCommand::resident_host_creator_open},
        std::pair{"native-resident-host-creator-fixture", NativeCommand::resident_host_creator_fixture},
        std::pair{"native-resident-host-travel", NativeCommand::resident_host_travel},
        std::pair{"native-resident-host-scripted-travel", NativeCommand::resident_host_scripted_travel},
        std::pair{"native-resident-host-matrix-travel", NativeCommand::resident_host_matrix_travel},
        std::pair{"native-resident-host-recovery-travel", NativeCommand::resident_host_recovery_travel},
        std::pair{"native-resident-host-dream-travel", NativeCommand::resident_host_dream_travel},
        std::pair{"native-resident-host-travel-release", NativeCommand::resident_host_travel_release}
    };
    constexpr std::array host_guest_actions{
        std::pair{host_guest_bind_action, NativeCommand::host_guest_bind},
        std::pair{host_guest_retain_action, NativeCommand::host_guest_retain},
        std::pair{host_guest_capture_action, NativeCommand::host_guest_capture},
        std::pair{host_guest_capture_retained_action, NativeCommand::host_guest_capture_retained},
        std::pair{host_guest_release_retained_action, NativeCommand::host_guest_release_retained}
    };
    enum class ResidentOwner { none, guest, host };
    struct ResidentGuestEvent
    {
        std::string_view kind, message;
        std::string scope, request, session, visit, map;
        RC::Unreal::FWeakObjectPtr instance, save;
        std::optional<silverfish::native_fresh_clock::WorldStart> start;
        std::uint16_t port{};
        bool static_seed_present{}, covered{};
    };
    constexpr std::size_t resident_guest_event_limit = 8;
    thread_local std::deque<ResidentGuestEvent> resident_guest_events;
    std::mutex mutex;
    std::mutex status_mutex;
    std::condition_variable changed;
    silverfish::local_bridge::ResidentCrateInputWake resident_crate_input_wake;
    bool runtime_initialized{};
    // Installing the native hooks and attaching a command consumer are separate startup steps.
    bool script_driver_ready{};
    bool coop_lua_registered{};
    bool attached{};
    bool native_title_attached{};
    ResidentOwner native_resident_owner{};
    bool native_resident_retiring{};
    using BridgeClock = std::chrono::steady_clock;
    constexpr auto resident_status_period = std::chrono::milliseconds{50};
    constexpr auto resident_title_lifetime = std::chrono::milliseconds{500};
    struct ResidentTitleLease
    {
        RC::Unreal::FWeakObjectPtr world, controller;
        std::uint64_t first{}, last{};
        BridgeClock::time_point expiry;
    };
    ResidentTitleLease native_resident_title;
    ResidentOwner native_resident_pending{};
    BridgeClock::time_point native_resident_title_expiry;
    BridgeClock::time_point native_resident_next_sample;
    std::uint64_t native_resident_sequence{};
    std::string native_resident_ack;
    std::atomic<bool> native_title_retiring{};
    std::atomic<bool> native_title_needs_status{};
    std::uint64_t native_title_sequence{};
    std::int64_t last_ticket{};
    std::int64_t active_ticket{};
    State state{State::idle};
    std::string command;
    std::shared_ptr<const std::string> typed_command_body;
    struct FastHeader
    {
        std::size_t length{};
        int fields{};
    };
    FastHeader fast_header;
    std::vector<std::string> fast_actions;
    std::atomic<bool> fast_queued{};
    std::atomic<NativeCommand> native_queued{};
    std::atomic<bool> native_dispatch_installed{};
    Hooks::GlobalCallbackId native_dispatch_hook = Hooks::ERROR_ID;
    Hooks::GlobalCallbackId native_prop_settlement_hook = Hooks::ERROR_ID;
    struct FastBridgeProfile
    {
        std::int64_t skips{}, invocations{}, takes{}, claims{};
        std::int64_t taken_ticket{}, claimed_ticket{};
    };
    thread_local FastBridgeProfile fast_profile;
    struct ClockDispatchProfile
    {
        std::int64_t accepted{}, refused{}, clock_sequence{}, status_sequence{};
        std::string id, map, pawn, epoch;
    };
    thread_local ClockDispatchProfile clock_profile;
    thread_local std::deque<std::shared_ptr<const std::string>> health_profile;
    std::shared_ptr<const std::string> reply;
    bool worker_status_enabled{};
    bool resident_status_enabled{};
    std::shared_ptr<const std::string> status_frame;
    std::uint64_t status_revision{};
    std::deque<std::string> input;
    bool crate_outcome_input_enabled{};
    std::string prop_poses;
    struct GuestSprintFrame
    {
        std::string fields;
        BridgeClock::time_point expires;
    };
    GuestSprintFrame guest_sprint_frame;
    constexpr std::uint32_t guest_sprint_frame_limit = 4096;
    std::string local_prop_pose;
    std::string stock_loot_motion;
    std::string local_avatar_pose;
    std::string remote_avatar_poses;
    BridgeClock::time_point remote_avatar_pose_received;
    std::string remote_footsteps;
    BridgeClock::time_point remote_footsteps_expires;
    struct ResidentFootstepFrame
    {
        std::string payload;
        BridgeClock::time_point expires;
    };
    std::deque<ResidentFootstepFrame> resident_footstep_frames;
    struct WeaponCue
    {
        std::string record;
        std::chrono::steady_clock::time_point expires;
    };
    std::deque<WeaponCue> weapon_cues;
    std::string weapon_cue_area;
    std::size_t weapon_cue_bytes{};
    bool weapon_cues_enabled{};
    std::int64_t native_events_heartbeat{}, stock_board_heartbeat{}, host_dig_heartbeat{};
    std::int64_t zone_heartbeat{};
    std::string zone_roster;

    struct GuestInteractionLease
    {
        std::int64_t stamp{};
        std::uint32_t features{};
        std::string area;
        std::string pawn;
    };
    GuestInteractionLease guest_interaction_lease;

    bool timing_fixture_enabled();

    bool fast_profile_enabled()
    {
        static const bool enabled = timing_fixture_enabled();
        return enabled;
    }

    bool plain_bridge_token(std::string_view token)
    {
        return !token.empty() && token.size() <= 80 && std::ranges::all_of(token, [](char byte) {
            return (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') ||
                (byte >= '0' && byte <= '9') || byte == '_' || byte == '.' || byte == '-';
        });
    }

    constexpr std::array resident_guest_loot_actions{
        std::pair{bag_frame_action.data(), NativeCommand::resident_bag_frame},
        std::pair{bag_apply_action.data(), NativeCommand::resident_bag_apply},
        std::pair{"native-loot-roll-local", NativeCommand::resident_crate_roll},
        std::pair{"native-resident-crate-project", NativeCommand::resident_crate_project},
        std::pair{"native-world-loot-frame", NativeCommand::resident_world_loot_frame},
        std::pair{"native-world-loot-retire", NativeCommand::resident_world_loot_retire},
        std::pair{"native-world-loot-present-claim", NativeCommand::resident_world_loot_claim},
        std::pair{"native-world-loot-cancel-preview", NativeCommand::resident_world_loot_cancel_preview},
        std::pair{"native-resident-placed-pickup-view", NativeCommand::resident_placed_view},
        std::pair{"native-resident-inventory-drop-release", NativeCommand::resident_world_drop_release}
    };
    constexpr std::array resident_host_loot_actions{
        std::pair{bag_frame_action.data(), NativeCommand::resident_bag_frame},
        std::pair{bag_claim_action.data(), NativeCommand::resident_bag_claim},
        std::pair{bag_read_action.data(), NativeCommand::resident_bag_read},
        std::pair{bag_receipt_action.data(), NativeCommand::resident_bag_receipt},
        std::pair{matrix_stock_action.data(), NativeCommand::resident_matrix_stock},
        std::pair{"native-loot-open", NativeCommand::resident_host_crate_open},
        std::pair{"native-loot-adopt-outcome", NativeCommand::resident_crate_adopt},
        std::pair{"native-loot-recover-outcome", NativeCommand::resident_crate_adopt},
        std::pair{"native-loot-claim", NativeCommand::resident_crate_claim},
        std::pair{"native-loot-claim-recover", NativeCommand::resident_crate_claim},
        std::pair{"native-loot-flush-escrows", NativeCommand::resident_crate_flush},
        std::pair{"native-loot-release-escrows", NativeCommand::resident_crate_release},
        std::pair{"native-loot-retire-runtime-escrows", NativeCommand::resident_runtime_crate_retire},
        std::pair{"native-loot-replenishment-check", NativeCommand::resident_crate_replenishment},
        std::pair{"native-resident-placed-pickup", NativeCommand::resident_placed_claim},
        std::pair{"native-resident-placed-respawns", NativeCommand::resident_placed_respawns},
        std::pair{"native-resident-drop-escrow", NativeCommand::resident_drop_escrow},
        std::pair{"native-resident-transport-stock", NativeCommand::resident_transport_stock},
        std::pair{"native-resident-host-rest-travel", NativeCommand::resident_rest_travel},
        std::pair{"native-resident-green-options", NativeCommand::resident_cube_options},
        std::pair{"native-resident-dream-stock", NativeCommand::resident_dream_stock},
        std::pair{"native-world-loot-frame", NativeCommand::resident_world_loot_frame},
        std::pair{"native-world-loot-retire", NativeCommand::resident_world_loot_retire},
        std::pair{"native-resident-inventory-drop-release", NativeCommand::resident_world_drop_release}
    };

    bool resident_loot_command(NativeCommand action)
    {
        const auto matches = [action](const auto& entry) { return entry.second == action; };
        return std::ranges::any_of(resident_guest_loot_actions, matches) ||
            std::ranges::any_of(resident_host_loot_actions, matches);
    }

    bool resident_weather_command(NativeCommand action)
    {
        return action == NativeCommand::resident_world_view || action == NativeCommand::resident_lightning ||
            action == NativeCommand::resident_siren || action == NativeCommand::resident_storm;
    }

    bool resident_quest_command(NativeCommand action)
    {
        return action == NativeCommand::resident_board_catalog || action == NativeCommand::resident_board_contract ||
            action == NativeCommand::resident_broker_station || action == NativeCommand::resident_broker_offer ||
            action == NativeCommand::resident_board_view || action == NativeCommand::resident_quest_capture ||
            action == NativeCommand::resident_quest_project || action == NativeCommand::resident_quest_photo ||
            action == NativeCommand::resident_quest_dialogue || action == NativeCommand::resident_dialogue_turnin ||
            action == NativeCommand::resident_quest_xp ||
            action == NativeCommand::resident_quest_xp_project;
    }

    bool resident_quest_field_count(NativeCommand action, std::size_t count)
    {
        switch (action)
        {
            case NativeCommand::resident_board_catalog: return count >= 4 && count <= 6;
            case NativeCommand::resident_board_contract:
            case NativeCommand::resident_broker_station: return count == 7 || count == 10 || count == 11;
            case NativeCommand::resident_broker_offer: return count == 7 || count == 10;
            case NativeCommand::resident_board_view: return count == 7;
            case NativeCommand::resident_quest_capture: return count == 3;
            case NativeCommand::resident_quest_photo: return count == 10;
            case NativeCommand::resident_quest_dialogue: return count == 8;
            case NativeCommand::resident_dialogue_turnin: return count == 7 || count == 10 || count == 11;
            case NativeCommand::resident_quest_project: return count == 9;
            case NativeCommand::resident_quest_xp: return count == 7;
            case NativeCommand::resident_quest_xp_project: return count == 8;
            default: return false;
        }
    }

    bool barter_view_field_count(std::string_view action, std::size_t count)
    {
        namespace barter = silverfish::native_resident_barter;
        if (action == barter::paint_action) return count == 8;
        if (action == barter::settle_action) return count == 10;
        return (action == barter::refuse_action || action == barter::busy_action) && count == 9;
    }

    bool shop_view_field_count(std::string_view action, std::size_t count)
    {
        if (action == shop_render_action) return count == 8;
        if (action == shop_refresh_action) return count == 4;
        if (action == shop_unavailable_action) return count == 5 || count == 6;
        return action == shop_unload_finished_action && count == 6;
    }

    bool shop_item_field_count(std::span<const std::string_view> fields)
    {
        return (fields.size() == 12 && fields[7] == "remove") ||
            (fields.size() == 13 && (fields[7] == "receive" || fields[7] == "reduce" || fields[7] == "restore-ammo"));
    }

    bool merchant_mutation(std::string_view action)
    {
        return action == merchant_sell_action || action == merchant_buy_action || action == merchant_buy_quantity_action;
    }

    bool merchant_field_count(std::string_view action, std::size_t count)
    {
        if (action == silverfish::stock_trade_menu::presence_action) return count == 7 || count == 9;
        if (action == merchant_list_action) return count >= 3 && count <= 5;
        if (action == merchant_quote_action) return count >= 4 && count <= 6;
        if (action == merchant_recover_action) return count >= 8 && count <= 10;
        return merchant_mutation(action) && count >= 7 && count <= 9;
    }

    constexpr std::size_t resident_travel_first_guest = 9;
    constexpr std::size_t resident_dream_first_guest = 11;
    constexpr auto resident_travel_guest_limit = silverfish::session_observation::resident_party_guest_limit;

    std::size_t native_field_limit(NativeCommand action)
    {
        if (resident_loot_command(action)) return 69;
        if (action == NativeCommand::reload_project) return 21;
        if (action == NativeCommand::resident_storm) return 18;
        if (action == NativeCommand::resident_host_dream_travel)
            return resident_dream_first_guest + 2 * resident_travel_guest_limit;
        if (action == NativeCommand::resident_prop_host) return prop_handoff_fields;
        if (action == NativeCommand::resident_package_handoff)
            return 9 + 3 * silverfish::session_observation::host_roster_limit;
        return action == NativeCommand::resident_world_view ? 27 : 17;
    }

    bool resident_prop_host_fields(std::span<const std::string_view> fields)
    {
        if (fields.size() == 17 || fields.size() == 18) return fields[4] == "grab";
        return (fields.size() == 12 || fields.size() == prop_handoff_fields) &&
            (fields[4] == "drop" || fields[4] == "throw");
    }

    bool resident_weather_field_count(NativeCommand action, std::size_t count)
    {
        if (action == NativeCommand::resident_siren) return count == 7;
        if (action == NativeCommand::resident_lightning) return count == 10;
        if (action == NativeCommand::resident_storm) return count == 4 || count == 11 || count == 18;
        return count == 18 || count == 23 || count == 27;
    }

    NativeCommand classify_native_command(std::string_view payload, ResidentOwner owner)
    {
        if (payload.size() > command_limit ||
            !native_dispatch_installed.load(std::memory_order_acquire)) return NativeCommand::none;
        const auto id_end = payload.find('\t');
        if (id_end == payload.npos) return NativeCommand::none;
        payload.remove_prefix(id_end + 1);
        const auto action_end = payload.find('\t');
        if (action_end == payload.npos) return NativeCommand::none;
        const auto action = payload.substr(0, action_end);
        const auto combat_action = action.ends_with(resident_combat_read_suffix)
            ? action.substr(0, action.size() - resident_combat_read_suffix.size()) : action;
        if (owner != ResidentOwner::none && resident_status_enabled && !coop_lua_registered)
        {
            if (action == "native-resident-weapon-cues-play") return NativeCommand::resident_weapon_cues;
            if (action == "native-resident-voice-play") return NativeCommand::resident_voice;
            if (action == "native-resident-avatar-project") return NativeCommand::resident_avatar;
            if (action == "native-resident-scientist-progress") return NativeCommand::resident_scientist_progress;
            if (action == board_open_action || action == board_result_action)
                return NativeCommand::resident_board_view;
            if (owner == ResidentOwner::guest)
            {
                if (action == quest_project_action) return NativeCommand::resident_quest_project;
                if (action == quest_xp_projection_action) return NativeCommand::resident_quest_xp_project;
                if (action == "native-resident-escape-show") return NativeCommand::resident_escape;
                if (action == wallet_sync_action) return NativeCommand::resident_wallet_sync;
                if (action == breakables_action) return NativeCommand::resident_breakables_project;
                if (action == acid_action) return NativeCommand::resident_acid_project;
                if (action == fixed_props_action) return NativeCommand::resident_fixed_project;
                if (action == drum_fire_action) return NativeCommand::resident_drum_fire_project;
                if (action == canisters_action) return NativeCommand::resident_mobile_canisters_project;
                if (action == stock_explosion_action) return NativeCommand::resident_stock_explosion_play;
                if (action == "native-resident-weapon-prop-ack") return NativeCommand::resident_weapon_prop_ack;
                if (action == electrodes_action) return NativeCommand::resident_electrodes_project;
                if (action == angler_action) return NativeCommand::resident_angler_project;
                if (action == jammer_action) return NativeCommand::resident_jammer_project;
                if (action == runtime_walls_action) return NativeCommand::resident_runtime_walls_project;
                if (action == reputation_project_action) return NativeCommand::resident_reputation_project;
                if (action == party_guest_action) return NativeCommand::resident_party_guest;
                if (action == party_markers_action) return NativeCommand::resident_party_markers;
                if (action == "native-resident-guest-hurt") return NativeCommand::resident_hurt;
                if (action == wipe_guest_action) return NativeCommand::resident_wipe_guest;
                if (action == prop_arm_action) return NativeCommand::resident_prop_arm;
                if (action == prop_refuse_action) return NativeCommand::resident_prop_refuse;
                if (action == "native-resident-mindcore-guest-lease") return NativeCommand::resident_mindcore_guest_lease;
                if (action == "native-resident-tape-project") return NativeCommand::resident_tape_project;
                if (action == "native-resident-tape-notice") return NativeCommand::resident_tape_notice;
                if (action == "native-resident-cash-popup") return NativeCommand::resident_cash_popup;
                namespace barter = silverfish::native_resident_barter;
                if (action == barter::paint_action || action == barter::settle_action ||
                    action == barter::refuse_action || action == barter::busy_action)
                    return NativeCommand::resident_barter_view;
                if (action == silverfish::native_resident_sewer::view_action ||
                    action == silverfish::native_resident_sewer::settlement_action) return NativeCommand::resident_sewer_guest;
                if (action == take_ammo_guest_action) return NativeCommand::resident_take_ammo_guest;
                if (action == shop_item_action) return NativeCommand::resident_shop_item;
                if (action == shop_render_action || action == shop_refresh_action || action == shop_unavailable_action ||
                    action == shop_unload_finished_action) return NativeCommand::resident_shop_view;
                for (const auto& [name, command] : resident_guest_loot_actions)
                    if (action == name) return command;
            }
            else
            {
                if (action == board_catalog_action) return NativeCommand::resident_board_catalog;
                if (action == party_host_action) return NativeCommand::resident_party_host;
                if (action == wipe_host_action) return NativeCommand::resident_wipe_host;
                if (action == prop_action) return NativeCommand::resident_prop_host;
                if (action == "native-resident-mindcore-carry") return NativeCommand::resident_mindcore_carry;
                if (action == "native-resident-tape-authority") return NativeCommand::resident_tape_authority;
                if (action == "native-resident-package-handoff") return NativeCommand::resident_package_handoff;
                if (action == "native-resident-sealed-package" || action == "native-resident-sealed-package-recover")
                    return NativeCommand::resident_sealed_package;
                if (action == "native-resident-ladder") return NativeCommand::resident_ladder_apply;
                if (action == board_contract_action) return NativeCommand::resident_board_contract;
                if (action == broker_station_action) return NativeCommand::resident_broker_station;
                if (action == broker_offer_action) return NativeCommand::resident_broker_offer;
                if (action == quest_capture_action) return NativeCommand::resident_quest_capture;
                if (action == quest_photo_action) return NativeCommand::resident_quest_photo;
                if (action == quest_dialogue_action && id_end + 1 + payload.size() <=
                    silverfish::native_stock_quest_journal::note_report_limit + 1024)
                    return NativeCommand::resident_quest_dialogue;
                if (action == dialogue_turnin_action) return NativeCommand::resident_dialogue_turnin;
                if (action == rest_inspect_action) return NativeCommand::resident_rest_inspect;
                if (action == rest_apply_action) return NativeCommand::resident_rest_apply;
                if (action == quest_xp_action) return NativeCommand::resident_quest_xp;
                if (action == wallet_report_action) return NativeCommand::resident_wallet_report;
                if (action == silverfish::native_resident_barter::catalog_action) return NativeCommand::resident_barter_catalog;
                if (action == silverfish::native_resident_barter::exchange_action) return NativeCommand::resident_barter_exchange;
                if (action == silverfish::native_resident_sewer::authority_action) return NativeCommand::resident_sewer_host;
                if (action == take_ammo_host_action) return NativeCommand::resident_take_ammo_host;
                if (action == merchant_list_action || action == merchant_quote_action || action == merchant_recover_action ||
                    merchant_mutation(action) || action == silverfish::stock_trade_menu::presence_action)
                    return NativeCommand::resident_merchant;
                if (action == resident_cooked_meal_action) return NativeCommand::resident_cooked_meal;
                if (action == resident_passive_tick_action) return NativeCommand::resident_passive_tick;
                if ((action == resident_personal_consumable_action || action == resident_personal_consumable_recover) &&
                    id_end + 1 + payload.size() <= resident_item_use_limit)
                    return NativeCommand::resident_personal_consumable;
                if (combat_action == "native-resident-weapon-reload-result" &&
                    id_end + 1 + payload.size() <= silverfish::native_guest_item::resident_reload_body_limit + 1024)
                    return NativeCommand::resident_weapon_reload_result;
                if (combat_action == resident_melee_action && id_end + 1 + payload.size() <= resident_melee_frame_limit)
                    return NativeCommand::resident_melee_contact;
                if (combat_action == "native-resident-inventory-layout" &&
                    id_end + 1 + payload.size() <= silverfish::native_guest_item::resident_stash_report_limit + 1024)
                    return NativeCommand::resident_inventory_layout;
                for (const auto& [name, command] : resident_host_loot_actions)
                    if (action == name) return command;
            }
        }
        if (id_end + 1 + payload.size() > native_reload_command_limit) return NativeCommand::none;
        if (owner == ResidentOwner::guest && action == guest_reload_project_action) return NativeCommand::reload_project;
        if (id_end + 1 + payload.size() > native_command_limit) return NativeCommand::none;
        if (resident_status_enabled && !coop_lua_registered && action == "native-map-package")
            return NativeCommand::campaign_map_package;
        if (owner == ResidentOwner::host && resident_status_enabled && !coop_lua_registered)
        {
            if (action == "native-guest-weapon-select") return NativeCommand::resident_equipment_select;
            if (action == "native-guest-weapon-reload") return NativeCommand::resident_weapon_reload;
            if (combat_action == "native-resident-dig-contact") return NativeCommand::resident_dig_contact;
            if (combat_action == "native-resident-throwable") return NativeCommand::resident_throwable;
            if (combat_action == "native-resident-weapon-shot") return NativeCommand::resident_weapon_shot;
            if (combat_action == "native-resident-weapon-contact") return NativeCommand::resident_weapon_contact;
            if (action == "native-resident-lockpick") return NativeCommand::resident_lockpick;
            if (action == "native-resident-stock-switch-report") return NativeCommand::resident_power_report;
        }
        if (owner == ResidentOwner::host && resident_status_enabled && !coop_lua_registered &&
            action == "native-stock-door-guest-interact")
            return NativeCommand::resident_door_dispatch;
        if (owner == ResidentOwner::guest && resident_status_enabled && !coop_lua_registered &&
            action == "native-stock-door-project")
            return NativeCommand::resident_door_project;
        if (owner == ResidentOwner::guest && resident_status_enabled && !coop_lua_registered)
        {
            if (action == "native-stock-door-preview-cancel") return NativeCommand::resident_door_preview_cancel;
            if (action == "native-resident-lockpick-project") return NativeCommand::resident_lockpick_project;
            if (action == "native-resident-stock-switch-project") return NativeCommand::resident_power_project;
            if (action == "native-stock-switch-release-local") return NativeCommand::resident_power_release;
            if (action == guest_world_view_action) return NativeCommand::resident_world_view;
            if (action == guest_lightning_action) return NativeCommand::resident_lightning;
            if (action == guest_siren_action) return NativeCommand::resident_siren;
            if (action == guest_storm_action) return NativeCommand::resident_storm;
        }
        if (owner != ResidentOwner::guest && action == guest_inventory_capture_action) return NativeCommand::inventory_capture;
        if (owner == ResidentOwner::guest && action == guest_inventory_apply_action) return NativeCommand::inventory_apply;
        if (action == guest_clock_action) return NativeCommand::clock;
        if (owner == ResidentOwner::guest && action == guest_clock_fixture_action) return NativeCommand::clock_fixture;
        if (owner == ResidentOwner::guest && action == guest_reload_fixture_action) return NativeCommand::reload_fixture;
        if (action == guest_health_action) return NativeCommand::health;
        if (owner == ResidentOwner::host)
        {
            if (action == host_capture_action || action == typed_host_capture_action)
                return NativeCommand::resident_host_capture;
            for (const auto& [name, command] : host_guest_actions)
                if (action == name) return command;
        }
        for (const auto& [name, command] : resident_guest_actions)
            if (action == name) return command;
        for (const auto& [name, command] : resident_host_actions)
            if (action == name) return command;
        return NativeCommand::none;
    }

    bool resident_guest_command(NativeCommand action)
    {
        return std::ranges::any_of(resident_guest_actions, [action](const auto& entry) { return entry.second == action; });
    }

    bool host_guest_command(NativeCommand action)
    {
        return std::ranges::any_of(host_guest_actions, [action](const auto& entry) { return entry.second == action; });
    }


    bool resident_host_command(NativeCommand action)
    {
        return action == NativeCommand::resident_host_capture ||
            std::ranges::any_of(resident_host_actions, [action](const auto& entry) { return entry.second == action; });
    }

    FastHeader classify_fast_header(std::string_view payload)
    {
        if (fast_actions.empty() || payload.empty() || payload.size() > command_limit) return {};
        const auto end = payload.find_last_not_of("\r\n");
        if (end == payload.npos) return {};
        const auto line = payload.substr(0, end + 1);
        const auto id_end = line.find('\t');
        if (id_end == line.npos || !plain_bridge_token(line.substr(0, id_end))) return {};
        const auto after_id = line.substr(id_end + 1);
        const auto action = after_id.substr(0, after_id.find('\t'));
        if (!std::binary_search(fast_actions.begin(), fast_actions.end(), action, std::less<>{}) ||
            line.find_first_of(std::string_view{"\r\n\0", 3}) != line.npos) return {};
        const auto fields = std::ranges::count(line, '\t') + 1;
        return fields <= 256 ? FastHeader{line.size(), static_cast<int>(fields)} : FastHeader{};
    }

    template <bool profile>
    int dispatch_fast_command(lua_State* stack)
    {
        if (!fast_queued.load(std::memory_order_acquire))
        {
            if constexpr (profile) ++fast_profile.skips;
            return 0;
        }
        const auto takes = profile ? fast_profile.takes : 0;
        if constexpr (profile) ++fast_profile.invocations;
        lua_pushvalue(stack, lua_upvalueindex(1));
        lua_call(stack, 0, 0);
        if constexpr (profile)
        {
            if (fast_profile.takes != takes && fast_profile.taken_ticket == fast_profile.claimed_ticket)
                ++fast_profile.claims;
        }
        return 0;
    }

    int make_fast_command_callback(const Lua& lua)
    {
        auto* stack = lua.get_lua_state();
        if (lua_gettop(stack) != 2 || lua_type(stack, 1) != LUA_TTABLE || !lua_isfunction(stack, 2)) return 0;
        std::vector<std::string> actions;
        lua_pushnil(stack);
        while (lua_next(stack, 1))
        {
            if (lua_type(stack, -2) != LUA_TSTRING || !lua_isboolean(stack, -1) || !lua_toboolean(stack, -1) ||
                actions.size() >= 128)
            {
                lua_settop(stack, 2);
                return 0;
            }
            std::size_t size{};
            const auto* raw = lua_tolstring(stack, -2, &size);
            const std::string_view action{raw, size};
            if (!plain_bridge_token(action))
            {
                lua_settop(stack, 2);
                return 0;
            }
            actions.emplace_back(action);
            lua_pop(stack, 1);
        }
        if (actions.empty()) return 0;
        std::ranges::sort(actions);
        {
            std::lock_guard lock(mutex);
            fast_actions = std::move(actions);
            fast_header = state == State::queued ? classify_fast_header(command) : FastHeader{};
            fast_queued.store(fast_header.fields != 0, std::memory_order_release);
        }
        lua_pushvalue(stack, 2);
        lua_pushcclosure(stack, fast_profile_enabled() ? dispatch_fast_command<true> : dispatch_fast_command<false>, 1);
        return 1;
    }

    int find_object_by_path(const Lua& lua)
    {
        namespace Unreal = RC::Unreal;
        if (!Unreal::IsInGameThreadRaw() || !Unreal::UnrealInitializer::ShouldUseHashTables()) return 0;
        auto* stack = lua.get_lua_state();
        if (lua_gettop(stack) != 1 || lua_type(stack, 1) != LUA_TSTRING) return 0;
        std::size_t size{};
        const auto* raw = lua_tolstring(stack, 1, &size);
        constexpr int path_limit = 1024;
        if (!raw || size == 0 || size > path_limit) return 0;
        const std::string_view path{raw, size};
        const auto mount_end = path.find('/', 1);
        const auto package_end = path.find('.');
        if (!path.starts_with('/') || mount_end == std::string_view::npos || mount_end < 2 ||
            (package_end != std::string_view::npos &&
                (package_end <= mount_end + 1 || path.find('/', package_end) != std::string_view::npos)) ||
            path.substr(0, package_end).find(':') != std::string_view::npos) return 0;

        bool has_component = false;
        for (const unsigned char byte : path.substr(1))
        {
            if (byte <= ' ' || byte == 0x7f || byte == '\\' || byte == '\'' || byte == '"') return 0;
            if (byte == '/' || byte == '.' || byte == ':')
            {
                if (!has_component) return 0;
                has_component = false;
            }
            else has_component = true;
        }
        if (!has_component) return 0;

        std::array<wchar_t, path_limit + 1> wide{};
        if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, raw, static_cast<int>(size), wide.data(), path_limit))
            return 0;
        // The general UE4SS FindObject walks all UObjects after a hash miss.
        // A path to an unloaded object may legitimately miss around travel.
        auto* object = Unreal::FUObjectHashTables::StaticFindObjectByPath(nullptr, wide.data(), false, true);
        constexpr auto destroyed = static_cast<Unreal::EObjectFlags>(Unreal::RF_BeginDestroyed | Unreal::RF_FinishDestroyed);
        if (object && (object->HasAnyFlags(destroyed) || object->IsUnreachable())) object = nullptr;
        RC::LuaType::auto_construct_object(lua, object);
        return 1;
    }

    bool valid_lua_object(lua_State* stack, int index, const char* metatable)
    {
        if (!luaL_testudata(stack, index, metatable)) return false;
        lua_getfield(stack, index, "IsValid");
        if (!lua_iscfunction(stack, -1))
        {
            lua_pop(stack, 1);
            return false;
        }
        lua_pushvalue(stack, index);
        const bool live = lua_pcall(stack, 1, 1, 0) == LUA_OK && lua_toboolean(stack, -1);
        lua_pop(stack, 1);
        return live;
    }

    namespace observation = silverfish::session_observation;

    int read_session_pawn(const Lua& lua)
    {
        auto* stack = lua.get_lua_state();
        if (!RC::Unreal::IsInGameThreadRaw() || lua_gettop(stack) != 3 || !lua_isboolean(stack, 3) ||
            !luaL_testudata(stack, 1, "UWorld") || !valid_lua_object(stack, 2, "AActor")) return 0;
        auto* pawn = lua.get_userdata<RC::LuaType::AActor>(2, true).get_remote_cpp_object();
        auto* world = lua.get_userdata<RC::LuaType::UWorld>(1, true).get_remote_cpp_object();
        observation::Pawn values{};
        if (!observation::read_pawn(world, pawn, lua_toboolean(stack, 3), values)) return 0;
        lua.set_number(values.x);
        lua.set_number(values.y);
        lua.set_number(values.z);
        lua.set_number(values.max_health);
        if (values.health)
        {
            lua.set_number(*values.health);
            RC::LuaType::auto_construct_object(lua, values.save);
        }
        else
        {
            lua_pushnil(stack);
            lua_pushnil(stack);
        }
        return 6;
    }

    // Keep only wire values for the current game-thread observation. UObject
    // pointers belong to the synchronous census and the existing Lua adapter.
    struct SessionPawnRow
    {
        int guest_slot;
        std::string name, controller;
        double x, y, z, maximum;
        std::optional<double> health;
    };

    struct SessionRows
    {
        bool hosting;
        int clients;
        std::string map;
        std::vector<SessionPawnRow> pawns;
    };

    thread_local lua_Integer session_token{};
    thread_local std::optional<SessionRows> session_rows;

    std::string pawn_slot(int guest_slot)
    {
        if (guest_slot == 0) return "local";
        if (guest_slot == 1) return "guest";
        return "guest" + std::to_string(guest_slot);
    }

    int observe_native_session(const Lua& lua)
    {
        if (!RC::Unreal::IsInGameThreadRaw()) return 0;
        session_rows.reset();
        auto* stack = lua.get_lua_state();
        if (lua_gettop(stack) != 4 || lua_type(stack, 2) != LUA_TSTRING ||
            lua_type(stack, 3) != LUA_TSTRING || !lua_isboolean(stack, 4) ||
            !valid_lua_object(stack, 1, "UWorld")) return 0;
        const auto field = [stack](int index) {
            std::size_t size{};
            const auto* text = lua_tolstring(stack, index, &size);
            return std::string_view{text, size};
        };
        const auto seat = field(2);
        if (seat != "host" && seat != "client") return 0;
        const bool hosting = seat == "host";
        auto* world = lua.get_userdata<RC::LuaType::UWorld>(1, true).get_remote_cpp_object();
        auto observed = observation::observe(world, hosting ? observation::Seat::host : observation::Seat::guest,
            field(3), lua_toboolean(stack, 4));
        if (!observed) return 0;

        const auto set_text = [stack](const char* key, std::string_view text) {
            lua_pushlstring(stack, text.data(), text.size());
            lua_setfield(stack, -2, key);
        };
        const auto set_flag = [stack](const char* key, bool value) {
            lua_pushboolean(stack, value);
            lua_setfield(stack, -2, key);
        };
        const auto set_integer = [stack](const char* key, lua_Integer value) {
            lua_pushinteger(stack, value);
            lua_setfield(stack, -2, key);
        };
        const auto set_number = [stack](const char* key, double value) {
            lua_pushnumber(stack, value);
            lua_setfield(stack, -2, key);
        };
        const auto set_object = [&lua, stack](const char* key, RC::Unreal::UObject* object) {
            if (!object) return;
            RC::LuaType::auto_construct_object(lua, object);
            lua_setfield(stack, -2, key);
        };

        SessionRows rows{hosting, observed->clients, std::move(observed->map), {}};
        rows.pawns.reserve(observed->pawns.size());
        lua_createtable(stack, 0, 11);
        const int state = lua_gettop(stack);
        set_text("map", rows.map);
        set_flag("listening", true);
        set_flag("server", !hosting);
        set_integer("clients", rows.clients);
        set_number("connection_timeout", observed->connection_timeout);
        lua_pushvalue(stack, 1);
        lua_setfield(stack, state, "world");
        set_object("controller", observed->controller);
        lua_createtable(stack, static_cast<int>(observed->pawns.size()), 0);
        const int pawns = lua_gettop(stack);
        lua_createtable(stack, static_cast<int>(observed->pawns.size()) - 1, 0);
        const int guests = lua_gettop(stack);
        int index = 0;
        for (auto& pawn : observed->pawns)
        {
            lua_createtable(stack, 0, 12);
            set_object("pawn", pawn.actor);
            set_text("name", pawn.name);
            set_text("controller", pawn.controller_name);
            if (pawn.guest_slot) set_object("controller_object", pawn.controller);
            else
            {
                lua_getfield(stack, state, "controller");
                lua_setfield(stack, -2, "controller_object");
            }
            set_object("save", pawn.save);
            set_number("x", pawn.x);
            set_number("y", pawn.y);
            set_number("z", pawn.z);
            set_number("max_health", pawn.max_health);
            if (pawn.health) set_number("health", *pawn.health);
            set_text("kind", pawn.guest_slot ? "guest" : "local");
            lua_pushvalue(stack, -1);
            if (pawn.guest_slot)
            {
                lua_rawseti(stack, guests, pawn.guest_slot);
                set_text("slot", pawn_slot(pawn.guest_slot));
            }
            else lua_setfield(stack, state, "local_pawn");
            lua_rawseti(stack, pawns, ++index);
            rows.pawns.push_back({pawn.guest_slot, std::move(pawn.name), std::move(pawn.controller_name),
                pawn.x, pawn.y, pawn.z, pawn.max_health, pawn.health});
        }
        lua_setfield(stack, state, "guests");
        lua_setfield(stack, state, "pawns");
        session_rows.emplace(std::move(rows));
        if (session_token == (std::numeric_limits<lua_Integer>::max)()) session_token = 0;
        set_integer("native_session_token", ++session_token);
        return 1;
    }

    void clear()
    {
        active_ticket = 0;
        state = State::idle;
        fast_header = {};
        fast_queued.store(false, std::memory_order_release);
        native_queued.store(NativeCommand::none, std::memory_order_release);
        command.clear();
        typed_command_body.reset();
        reply.reset();
        changed.notify_all();
    }

    void clear_weapon_cues();

    void detach_worker(bool retire_status = false)
    {
        // Caller holds both bridge locks. Retire any outstanding ticket before releasing them.
        if (native_title_attached) native_title_retiring.store(true, std::memory_order_release);
        if (native_resident_owner != ResidentOwner::none) native_resident_retiring = true;
        if (native_resident_retiring || retire_status) native_resident_title_expiry = {};
        if (native_resident_pending != ResidentOwner::none || retire_status)
        {
            native_resident_pending = ResidentOwner::none;
            native_resident_title = {};
            status_frame.reset();
        }
        native_title_attached = false;
        native_title_needs_status.store(false, std::memory_order_release);
        attached = false;
        worker_status_enabled = false;
        if (retire_status || native_resident_retiring || !resident_status_enabled) status_frame.reset();
        input.clear();
        resident_crate_input_wake.detach();
        crate_outcome_input_enabled = false;
        prop_poses.clear();
        local_prop_pose.clear();
        stock_loot_motion.clear();
        local_avatar_pose.clear();
        remote_avatar_poses.clear();
        guest_sprint_frame = {};
        remote_footsteps.clear();
        resident_footstep_frames.clear();
        weapon_cues_enabled = false;
        clear_weapon_cues();
        native_events_heartbeat = stock_board_heartbeat = host_dig_heartbeat = 0;
        guest_interaction_lease = {};
        zone_heartbeat = 0;
        zone_roster.clear();
        clear();
    }

    int activate_script_driver(const Lua& lua)
    {
        bool active{};
        if (lua.get_stack_size() == 0 && RC::Unreal::IsInGameThreadRaw())
        {
            std::lock_guard lock(mutex);
            active = script_driver_ready = runtime_initialized && !native_title_attached &&
                !native_title_retiring.load(std::memory_order_relaxed) && native_resident_owner == ResidentOwner::none &&
                !native_resident_retiring;
        }
        lua.set_bool(active);
        return 1;
    }

    int read_runtime_lifecycle(const Lua& lua)
    {
        if (lua.get_stack_size() != 0) return 0;
        const char* lifecycle;
        {
            std::lock_guard lock(mutex);
            if (!runtime_initialized) lifecycle = "stopped";
            else if (attached) lifecycle = "attached";
            else lifecycle = script_driver_ready ? "ready" : "initialized";
        }
        lua.set_string(lifecycle);
        return 1;
    }

    int take(const Lua& lua)
    {
        std::string pending;
        std::int64_t ticket{};
        bool active{};
        {
            std::lock_guard lock(mutex);
            active = attached;
            // The native tick gets one admission attempt before Lua may take the ticket.
            if (state == State::queued && native_queued.load(std::memory_order_relaxed) == NativeCommand::none)
            {
                state = State::taken;
                fast_queued.store(false, std::memory_order_release);
                pending = std::move(command);
            }
            if (state == State::taken || state == State::running) ticket = active_ticket;
        }
        lua.set_bool(active);
        if (!ticket) return 1;
        lua.set_integer(ticket);
        if (pending.empty()) return 2;
        lua.set_string(pending);
        return 3;
    }

    int take_fast_command(const Lua& lua)
    {
        if (lua.get_stack_size() != 0 || !fast_queued.load(std::memory_order_acquire)) return 0;
        std::string pending;
        FastHeader header;
        std::int64_t ticket{};
        {
            std::lock_guard lock(mutex);
            if (state != State::queued || !fast_header.fields ||
                native_queued.load(std::memory_order_relaxed) != NativeCommand::none)
                return 0;
            state = State::taken;
            fast_queued.store(false, std::memory_order_release);
            pending = std::move(command);
            header = fast_header;
            ticket = active_ticket;
        }
        if (fast_profile_enabled())
        {
            ++fast_profile.takes;
            fast_profile.taken_ticket = ticket;
        }
        lua.set_integer(ticket);
        auto* stack = lua.get_lua_state();
        lua_createtable(stack, header.fields, 0);
        const std::string_view line{pending.data(), header.length};
        std::size_t start{};
        for (int field = 1; field <= header.fields; ++field)
        {
            const auto end = line.find('\t', start);
            const auto value = line.substr(start, end == line.npos ? end : end - start);
            lua_pushlstring(stack, value.data(), value.size());
            lua_rawseti(stack, -2, field);
            if (end != line.npos) start = end + 1;
        }
        return 2;
    }

    int read_fast_profile(const Lua& lua)
    {
        if (lua.get_stack_size() != 0) return 0;
        lua.set_integer(fast_profile.skips);
        lua.set_integer(fast_profile.invocations);
        lua.set_integer(fast_profile.takes);
        lua.set_integer(fast_profile.claims);
        return 4;
    }

    int claim_command(const Lua& lua)
    {
        if (lua.get_stack_size() != 1 || !lua.is_integer()) return 0;
        const auto ticket = lua.get_integer();
        bool claimed{};
        {
            std::lock_guard lock(mutex);
            claimed = state == State::taken && ticket == active_ticket;
            if (claimed) state = State::running;
        }
        if (claimed && fast_profile_enabled()) fast_profile.claimed_ticket = ticket;
        lua.set_bool(claimed);
        return 1;
    }

    int stash_body_limit(const Lua& lua)
    {
        lua.set_integer(silverfish::local_catalog_ticket::stash_body_limit);
        return 1;
    }

    constexpr lua_Integer status_row_slots = 1024;
    constexpr std::size_t status_row_reuse_limit = 512;
    char status_row_cache_key;

    void push_status_row(lua_State* stack, std::string_view row)
    {
        // Lua already interns strings up to 40 bytes. Keep longer recurring rows per
        // Lua VM with a bounded array, and compare all bytes before reusing a match.
        if (row.size() <= 40 || row.size() > status_row_reuse_limit)
        {
            lua_pushlstring(stack, row.data(), row.size());
            return;
        }
        if (lua_rawgetp(stack, LUA_REGISTRYINDEX, &status_row_cache_key) != LUA_TTABLE)
        {
            lua_pop(stack, 1);
            lua_createtable(stack, status_row_slots, 0);
            lua_pushvalue(stack, -1);
            lua_rawsetp(stack, LUA_REGISTRYINDEX, &status_row_cache_key);
        }
        const auto slot = 1 + static_cast<lua_Integer>(std::hash<std::string_view>{}(row) % status_row_slots);
        std::size_t size{};
        const auto* existing = lua_rawgeti(stack, -1, slot) == LUA_TSTRING ? lua_tolstring(stack, -1, &size) : nullptr;
        if (!existing || std::string_view{existing, size} != row)
        {
            lua_pop(stack, 1);
            lua_pushlstring(stack, row.data(), row.size());
            lua_pushvalue(stack, -1);
            lua_rawseti(stack, -3, slot);
        }
        lua_remove(stack, -2);
    }

    std::string_view number_field(double value, std::array<char, 64>& buffer)
    {
        auto size = std::snprintf(buffer.data(), buffer.size(), LUA_NUMBER_FMT, static_cast<LUAI_UACNUMBER>(value));
        if (size <= 0 || static_cast<std::size_t>(size) >= buffer.size() - 2) return {};
        // Match Lua's stock presentation for integral floats, including negative zero.
        if (buffer[std::strspn(buffer.data(), "-0123456789")] == '\0')
        {
            buffer[size++] = lua_getlocaledecpoint();
            buffer[size++] = '0';
        }
        return {buffer.data(), std::size_t(size)};
    }

    std::string_view number_field(lua_State* stack, int index, std::array<char, 64>& buffer)
    {
        if (lua_isinteger(stack, index))
        {
            const auto size = std::snprintf(buffer.data(), buffer.size(), LUA_INTEGER_FMT,
                static_cast<LUAI_UACINT>(lua_tointeger(stack, index)));
            if (size > 0 && static_cast<std::size_t>(size) < buffer.size()) return {buffer.data(), std::size_t(size)};
            return {};
        }
        return number_field(lua_tonumber(stack, index), buffer);
    }

    void append_status_field(std::string& row, std::string_view field)
    {
        const auto start = row.size();
        row.append(field);
        for (std::size_t index = start; index < row.size(); ++index)
        {
            auto& byte = row[index];
            if (std::iscntrl(static_cast<unsigned char>(byte))) byte = ' ';
        }
    }

    template<bool reuse, bool stack_numbers = true>
    int format_status_row(const Lua& lua)
    {
        auto* stack = lua.get_lua_state();
        const auto count = lua_gettop(stack);
        std::string row;
        for (int index = 1; index <= count; ++index)
        {
            if (index > 1) row.push_back('\t');
            const auto type = lua_type(stack, index);
            switch (type)
            {
            case LUA_TBOOLEAN:
                if (lua_toboolean(stack, index)) row.append("true");
                break;
            case LUA_TNUMBER:
            case LUA_TSTRING:
            {
                std::array<char, 64> buffer;
                std::string_view field;
                if constexpr (stack_numbers)
                {
                    if (type == LUA_TNUMBER)
                    {
                        field = number_field(stack, index, buffer);
                        if (field.empty()) return 0;
                    }
                }
                if (!field.data())
                {
                    std::size_t length{};
                    const auto* text = lua_tolstring(stack, index, &length);
                    field = {text, length};
                }
                append_status_field(row, field);
                break;
            }
            default:
                // Preserve Lua's handling of nils and custom tostring behavior.
                return 0;
            }
        }
        if constexpr (reuse)
            push_status_row(stack, row);
        else
            lua.set_string(row);
        return 1;
    }

    bool environment_enabled(const wchar_t* name)
    {
        wchar_t value[2]{};
        return GetEnvironmentVariableW(name, value, 2) == 1 && value[0] == L'1';
    }

    ResidentOwner native_resident_requested()
    {
        static const auto role = [] {
            const bool guest = environment_enabled(L"SILVERFISH_COOP_NATIVE_GUEST_STATUS");
            const bool host = environment_enabled(L"SILVERFISH_COOP_NATIVE_HOST_STATUS");
            if (guest == host) return ResidentOwner::none;
            return guest ? ResidentOwner::guest : ResidentOwner::host;
        }();
        return role;
    }

    thread_local std::string resident_friendly_fire_scope;

    bool native_selectable_requested()
    {
        static const bool enabled = environment_enabled(L"SILVERFISH_COOP_NATIVE_SELECTABLE_ROLE") &&
            !environment_enabled(L"SILVERFISH_COOP_NATIVE_GUEST_STATUS") &&
            !environment_enabled(L"SILVERFISH_COOP_NATIVE_HOST_STATUS");
        return enabled;
    }

    bool resident_party_enabled()
    {
        static const bool enabled = environment_enabled(L"SILVERFISH_COOP_NATIVE_EVENTS") &&
            (native_selectable_requested() || native_resident_requested() != ResidentOwner::none);
        return enabled;
    }

    // Caller holds mutex. The fixed modes continue observing title while unattached.
    bool produces_resident_status(ResidentOwner role)
    {
        return native_resident_requested() == role ||
            (native_selectable_requested() && native_resident_owner == role);
    }

    bool timing_fixture_enabled()
    {
        return environment_enabled(L"SILVERFISH_COOP_HEADLESS") &&
            environment_enabled(L"SILVERFISH_COOP_TITLE_FIXTURES");
    }

    int profile_stamp(const Lua& lua)
    {
        ULONG64 cycles{};
        if (!QueryThreadCycleTime(GetCurrentThread(), &cycles)) return 0;
        const auto now = std::chrono::steady_clock::now().time_since_epoch();
        lua.set_integer(std::chrono::duration_cast<std::chrono::microseconds>(now).count());
        lua.set_integer(static_cast<std::int64_t>(cycles));
        return 2;
    }


    struct TickMark
    {
        std::int64_t micros{};
        ULONG64 cycles{};
    };

    struct EngineInterval
    {
        std::int64_t sequence{}, micros{}, pre_micros{}, engine_micros{}, between_micros{};
        ULONG64 cycles{}, pre_cycles{}, engine_cycles{}, between_cycles{};
        std::int64_t viewport_calls{}, viewport_micros{};
        ULONG64 viewport_cycles{};
        std::int64_t begin_us{};
        TickMark title_in_engine, title_after_engine;
#ifdef SILVERFISH_PRIVATE_BLUEPRINT_TIMING
        std::optional<silverfish::local_bridge::IsolatedScriptFrame> script_dispatch;
#endif
    };

    struct EngineTickProfile
    {
        bool active{};
        TickMark early, late, post;
        std::int64_t count{};
        EngineInterval longest, longest_pre_tick, longest_engine_tick;
        std::int64_t scheduler_inside{}, scheduler_outside{};
        RC::Unreal::UGameViewportClient* viewport{};
        TickMark viewport_start;
        bool viewport_unpaired{};
        std::int64_t viewport_calls{}, viewport_micros{};
        ULONG64 viewport_cycles{};
        std::int64_t viewport_frames{}, viewport_unpaired_frames{}, viewport_outside{};
        TickMark title_in_engine, title_after_engine;
        BridgeClock::time_point isolated_deadline{};
        std::vector<std::int64_t> isolated_intervals;
        std::int64_t first_frame_begin_us{}, last_frame_end_us{};
        std::int64_t max_resident_us{}, max_dispatch_us{};
        std::int64_t max_crate_roll_us{}, max_crate_receipt_us{};
        silverfish::shared_loot::ResidentOpenPhases crate_open;
        bool crate_roll_dispatched_early{};
#ifdef SILVERFISH_PRIVATE_BLUEPRINT_TIMING
        std::optional<silverfish::local_bridge::IsolatedScriptSample> script_dispatch;
        std::optional<silverfish::fixture::blueprint_dispatch_timing::FrameTiming> script_frame;
#endif
#ifdef SILVERFISH_PRIVATE_NATURAL_GC
        std::optional<silverfish::fixture::stock_collection_witness::FrameWitness> collection_witness;
        silverfish::local_bridge::IsolatedCollectionSample collection_sample;
#endif
    };

    thread_local EngineTickProfile engine_profile;

    bool sampling_isolated_work()
    {
        return engine_profile.active && engine_profile.isolated_deadline != BridgeClock::time_point{};
    }

    class IsolatedWorkTimer
    {
        std::int64_t& maximum;
        BridgeClock::time_point started;

    public:
        explicit IsolatedWorkTimer(std::int64_t& maximum) : maximum(maximum)
        {
            if (sampling_isolated_work()) started = BridgeClock::now();
        }

        ~IsolatedWorkTimer()
        {
            if (started == BridgeClock::time_point{}) return;
            const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
                BridgeClock::now() - started).count();
            maximum = std::max(maximum, elapsed);
        }
    };

    Hooks::GlobalCallbackId engine_profile_early = Hooks::ERROR_ID;
    Hooks::GlobalCallbackId engine_profile_late = Hooks::ERROR_ID;
    Hooks::GlobalCallbackId engine_profile_post = Hooks::ERROR_ID;
    Hooks::GlobalCallbackId viewport_profile_pre = Hooks::ERROR_ID;
    Hooks::GlobalCallbackId viewport_profile_post = Hooks::ERROR_ID;
    constexpr auto engine_profile_owner = STR("SilverfishCoopNative");

    TickMark tick_mark()
    {
        TickMark mark{};
        if (QueryThreadCycleTime(GetCurrentThread(), &mark.cycles))
            mark.micros = std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
        return mark;
    }

    void record_engine_interval()
    {
        auto& sample = engine_profile;
        if (!sample.active) return;
        const bool isolated = sample.isolated_deadline != BridgeClock::time_point{};
        if (isolated && BridgeClock::now() >= sample.isolated_deadline)
        {
            sample.active = false;
            return;
        }
        const auto now = tick_mark();
        const auto [early, late, post] = std::tuple{sample.early, sample.late, sample.post};
#ifdef SILVERFISH_PRIVATE_NATURAL_GC
        if (sample.collection_witness) sample.collection_witness->observe(now.micros);
#endif
        if (early.micros > 0 && late.micros >= early.micros && post.micros >= late.micros && now.micros >= post.micros)
        {
            EngineInterval interval{++sample.count, now.micros - early.micros, late.micros - early.micros,
                post.micros - late.micros, now.micros - post.micros, now.cycles - early.cycles,
                late.cycles - early.cycles, post.cycles - late.cycles, now.cycles - post.cycles};
            if (sample.viewport_unpaired || sample.viewport || sample.viewport_micros > interval.engine_micros ||
                sample.viewport_cycles > interval.engine_cycles)
            {
                ++sample.viewport_unpaired_frames;
                interval.viewport_calls = -1;
            }
            else if (sample.viewport_calls > 0)
            {
                ++sample.viewport_frames;
                interval.viewport_calls = sample.viewport_calls;
                interval.viewport_micros = sample.viewport_micros;
                interval.viewport_cycles = sample.viewport_cycles;
            }
            if (isolated && sample.isolated_intervals.size() < sample.isolated_intervals.capacity())
            {
                // Keep the boundaries of complete frames using the marks already sampled.
                interval.begin_us = early.micros;
                interval.title_in_engine = sample.title_in_engine;
                interval.title_after_engine = sample.title_after_engine;
                if (sample.isolated_intervals.empty()) sample.first_frame_begin_us = early.micros;
                sample.last_frame_end_us = now.micros;
                sample.isolated_intervals.push_back(interval.micros);
#ifdef SILVERFISH_PRIVATE_NATURAL_GC
                if (sample.collection_witness && !sample.collection_sample.first_stale_us)
                {
                    const auto& witness = *sample.collection_witness;
                    auto& result = sample.collection_sample;
                    if (witness.last_live_us >= early.micros) ++result.observed_frames;
                    result.last_live_us = witness.last_live_us;
                    result.first_stale_us = witness.first_stale_us;
                    if (result.first_stale_us && result.last_live_us >= early.micros &&
                        result.first_stale_us <= now.micros)
                    {
                        result.frame_sequence = interval.sequence;
                        result.frame_begin_us = early.micros;
                        result.engine_begin_us = late.micros;
                        result.engine_end_us = post.micros;
                        result.frame_end_us = now.micros;
                    }
                }
#endif
            }
#ifdef SILVERFISH_PRIVATE_BLUEPRINT_TIMING
            if (auto& dispatch = sample.script_dispatch; dispatch)
            {
                if (auto& frame = sample.script_frame; frame)
                {
                    interval.script_dispatch = silverfish::local_bridge::IsolatedScriptFrame{
                        interval.sequence, interval.engine_micros, frame->calls, frame->prevented_calls,
                        frame->pre_callbacks_ns, frame->original_ns, frame->post_callbacks_ns};
                    ++dispatch->complete_frames;
                    dispatch->calls += frame->calls;
                    dispatch->interaction_ticks += frame->interaction_ticks;
                    dispatch->pre_callbacks_ns += frame->pre_callbacks_ns;
                    dispatch->dispatch_body_ns += frame->original_ns;
                    dispatch->post_callbacks_ns += frame->post_callbacks_ns;
                }
                else ++dispatch->unpaired_frames;
            }
#endif
            if (interval.micros > sample.longest.micros) sample.longest = interval;
            if (!sample.longest_pre_tick.sequence || interval.pre_micros > sample.longest_pre_tick.pre_micros)
                sample.longest_pre_tick = interval;
            if (!sample.longest_engine_tick.sequence || interval.engine_micros > sample.longest_engine_tick.engine_micros)
                sample.longest_engine_tick = interval;
        }
        sample.early = now;
        sample.late = sample.post = {};
        sample.title_in_engine = sample.title_after_engine = {};
        sample.viewport = nullptr;
        sample.viewport_start = {};
        sample.viewport_unpaired = false;
        sample.viewport_calls = sample.viewport_micros = 0;
#ifdef SILVERFISH_PRIVATE_BLUEPRINT_TIMING
        sample.script_frame.reset();
#endif
        sample.viewport_cycles = 0;
    }

    void begin_viewport_tick(RC::Unreal::UGameViewportClient* viewport)
    {
        auto& sample = engine_profile;
        if (!sample.active) return;
        if (sample.late.micros <= 0 || sample.post.micros > 0)
        {
            ++sample.viewport_outside;
            return;
        }
        if (!viewport || sample.viewport)
        {
            sample.viewport_unpaired = true;
            return;
        }
        sample.viewport = viewport;
        sample.viewport_start = tick_mark();
    }

    void end_viewport_tick(RC::Unreal::UGameViewportClient* viewport)
    {
        auto& sample = engine_profile;
        if (!sample.active || sample.late.micros <= 0 || sample.post.micros > 0) return;
        const auto now = tick_mark();
        const auto start = sample.viewport_start;
        if (!viewport || sample.viewport != viewport || start.micros < sample.late.micros ||
            now.micros < start.micros || now.cycles < start.cycles)
        {
            sample.viewport_unpaired = true;
            return;
        }
        sample.viewport = nullptr;
        ++sample.viewport_calls;
        sample.viewport_micros += now.micros - start.micros;
        sample.viewport_cycles += now.cycles - start.cycles;
    }

    void register_early_engine_tick_profile()
    {
        if (engine_profile_early != Hooks::ERROR_ID) return;
        // The Lua mod has not loaded its script yet. Its delayed EngineTick
        // callbacks are installed later. A witness verifies the order at run time.
        engine_profile_early = Hooks::RegisterEngineTickPreCallback(
            [](auto&, RC::Unreal::UEngine*, float, bool) { record_engine_interval(); },
            {false, false, engine_profile_owner, STR("Measure before the diagnostic Lua schedule")});
    }

    void unregister_tick_profile_hook(Hooks::GlobalCallbackId& hook)
    {
        if (hook != Hooks::ERROR_ID) Hooks::UnregisterCallback(hook);
        hook = Hooks::ERROR_ID;
    }

    void stop_engine_tick_profile()
    {
#ifdef SILVERFISH_PRIVATE_BLUEPRINT_TIMING
        silverfish::fixture::blueprint_dispatch_timing::disarm();
#endif
        for (auto* hook : {&engine_profile_early, &engine_profile_late, &engine_profile_post,
                          &viewport_profile_pre, &viewport_profile_post}) unregister_tick_profile_hook(*hook);
    }

    bool arm_engine_tick_profile()
    {
        if (engine_profile.active || engine_profile_early == Hooks::ERROR_ID) return false;
        if (engine_profile_late == Hooks::ERROR_ID)
        {
            engine_profile_late = Hooks::RegisterEngineTickPreCallback(
                [](auto&, RC::Unreal::UEngine*, float, bool) {
                    if (!engine_profile.active) return;
                    engine_profile.late = tick_mark();
#ifdef SILVERFISH_PRIVATE_NATURAL_GC
                    if (engine_profile.collection_witness)
                        engine_profile.collection_witness->observe(engine_profile.late.micros);
#endif
#ifdef SILVERFISH_PRIVATE_BLUEPRINT_TIMING
                    if (engine_profile.script_dispatch) silverfish::fixture::blueprint_dispatch_timing::reset_frame();
#endif
                }, {false, false, engine_profile_owner, STR("Measure after the diagnostic Lua schedule")});
            engine_profile_post = Hooks::RegisterEngineTickPostCallback(
                [](auto&, RC::Unreal::UEngine*, float, bool) {
                    if (!engine_profile.active) return;
#ifdef SILVERFISH_PRIVATE_BLUEPRINT_TIMING
                    if (engine_profile.script_dispatch)
                        engine_profile.script_frame = silverfish::fixture::blueprint_dispatch_timing::snapshot_frame();
#endif
                    engine_profile.post = tick_mark();
#ifdef SILVERFISH_PRIVATE_NATURAL_GC
                    if (engine_profile.collection_witness)
                        engine_profile.collection_witness->observe(engine_profile.post.micros);
#endif
                }, {false, false, engine_profile_owner, STR("Measure the end of a diagnostic engine tick")});
            if (engine_profile_late == Hooks::ERROR_ID || engine_profile_post == Hooks::ERROR_ID)
            {
                stop_engine_tick_profile();
                return false;
            }
            viewport_profile_pre = Hooks::RegisterGameViewportClientTickPreCallback(
                [](auto&, RC::Unreal::UGameViewportClient* viewport, float) { begin_viewport_tick(viewport); },
                {false, false, engine_profile_owner, STR("Begin diagnostic viewport tick")});
            viewport_profile_post = Hooks::RegisterGameViewportClientTickPostCallback(
                [](auto&, RC::Unreal::UGameViewportClient* viewport, float) { end_viewport_tick(viewport); },
                {false, false, engine_profile_owner, STR("End diagnostic viewport tick")});
            if (viewport_profile_pre == Hooks::ERROR_ID || viewport_profile_post == Hooks::ERROR_ID)
            {
                unregister_tick_profile_hook(viewport_profile_pre);
                unregister_tick_profile_hook(viewport_profile_post);
            }
        }
        engine_profile = {};
        engine_profile.active = true;
        return true;
    }

    int begin_engine_tick_profile(const Lua& lua)
    {
        if (lua.get_stack_size() != 0 || !arm_engine_tick_profile()) return 0;
        lua.set_bool(true);
        return 1;
    }

    int witness_engine_tick_profile(const Lua&)
    {
        auto& sample = engine_profile;
        if (sample.active && sample.early.micros > 0)
        {
            if (sample.late.micros == 0)
                ++sample.scheduler_inside;
            else
                ++sample.scheduler_outside;
        }
        return 0;
    }

    int finish_engine_tick_profile(const Lua& lua)
    {
        auto& sample = engine_profile;
        if (lua.get_stack_size() != 0 || !sample.active) return 0;
        sample.active = false;
        const auto& peak = sample.longest;
        lua.set_integer(sample.count);
        lua.set_integer(peak.micros);
        lua.set_integer(peak.pre_micros);
        lua.set_integer(peak.engine_micros);
        lua.set_integer(peak.between_micros);
        lua.set_integer(static_cast<std::int64_t>(peak.cycles));
        lua.set_integer(static_cast<std::int64_t>(peak.pre_cycles));
        lua.set_integer(static_cast<std::int64_t>(peak.engine_cycles));
        lua.set_integer(static_cast<std::int64_t>(peak.between_cycles));
        lua.set_integer(sample.scheduler_inside);
        lua.set_integer(sample.scheduler_outside);
        std::string phases = std::to_string(sample.viewport_frames);
        const auto append = [&phases](auto value) { phases += ','; phases += std::to_string(value); };
        append(sample.viewport_unpaired_frames);
        append(sample.viewport_outside);
        for (const auto* interval : std::array<const EngineInterval*, 3>{&peak, &sample.longest_pre_tick, &sample.longest_engine_tick})
        {
            phases += ';';
            phases += std::to_string(interval->sequence);
            append(interval->micros);
            append(interval->pre_micros);
            append(interval->engine_micros);
            append(interval->between_micros);
            append(interval->cycles);
            append(interval->pre_cycles);
            append(interval->engine_cycles);
            append(interval->between_cycles);
            append(interval->viewport_calls);
            append(interval->viewport_micros);
            append(interval->viewport_cycles);
        }
        lua.set_string(phases);
        return 12;
    }

    int enqueue_input(const Lua& lua)
    {
        if (lua.get_stack_size() != 1 || !lua.is_string()) return 0;
        lua.set_bool(silverfish::local_bridge::queue_input(std::string{lua.get_string()}));
        return 1;
    }

    bool publish_reply_frame(std::int64_t ticket, const std::shared_ptr<const std::string>& snapshot)
    {
        std::lock_guard lock(mutex);
        if (state != State::running || ticket != active_ticket) return false;
        if (!snapshot)
        {
            state = State::too_large;
        }
        else
        {
            reply = snapshot;
            state = State::replied;
        }
        changed.notify_all();
        return snapshot != nullptr;
    }

    std::optional<std::int64_t> unsigned_field(std::string_view field)
    {
        if (field.empty() || field.size() > 16 || field.front() < '0' || field.front() > '9') return {};
        std::int64_t value{};
        const auto end = field.data() + field.size();
        const auto result = std::from_chars(field.data(), end, value);
        if (result.ec != std::errc{} || result.ptr != end) return {};
        return value;
    }

    struct ClockCommand
    {
        std::string_view id, epoch, map;
        std::int64_t sequence, milliseconds;
    };

    struct NativeFields
    {
        std::array<std::string_view, 69> values;
        std::size_t count{};
    };

    std::optional<NativeFields> parse_native_command(std::string_view payload, std::size_t max_fields = 17)
    {
        const auto last = payload.find_last_not_of("\r\n");
        if (last == payload.npos) return {};
        payload = payload.substr(0, last + 1);
        if (payload.find_first_of(std::string_view{"\r\n\0", 3}) != payload.npos) return {};
        NativeFields fields{};
        while (fields.count < max_fields)
        {
            const auto separator = payload.find('\t');
            fields.values[fields.count++] = payload.substr(0, separator);
            if (separator == payload.npos)
                return plain_bridge_token(fields.values[0]) ? std::optional{fields} : std::nullopt;
            payload.remove_prefix(separator + 1);
        }
        return {};
    }

    bool title_command(NativeCommand action)
    {
        return action == NativeCommand::title_select || action == NativeCommand::title_release ||
            action == NativeCommand::title_menu_fixture ||
            action == NativeCommand::host_resume || action == NativeCommand::host_capture ||
            action == NativeCommand::host_zone || action == NativeCommand::host_leave ||
            action == NativeCommand::guest_join || action == NativeCommand::guest_rejoin ||
            action == NativeCommand::guest_leave || action == NativeCommand::campaign_map_package;
    }

    bool native_scope_id(std::string_view id)
    {
        return id.size() == 32 && id.find_first_not_of('0') != id.npos && std::ranges::all_of(id, [](char ch) {
            return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
        });
    }

    bool stock_generation(std::string_view name)
    {
        constexpr std::string_view prefix = "SFCoop_";
        return name.starts_with(prefix) && native_scope_id(name.substr(prefix.size()));
    }

    bool stock_creator_slot(std::string_view name)
    {
        constexpr std::string_view prefix = "SFCoopLive_";
        return name.starts_with(prefix) && native_scope_id(name.substr(prefix.size()));
    }

    template <typename Integer>
    std::optional<Integer> title_number(std::string_view field)
    {
        if (field.empty()) return {};
        Integer value{};
        const auto end = field.data() + field.size();
        const auto result = std::from_chars(field.data(), end, value);
        if (result.ec != std::errc{} || result.ptr != end) return {};
        return value;
    }

    std::optional<std::uint16_t> loopback_port(std::string_view field)
    {
        const auto port = title_number<std::uint16_t>(field);
        return port && *port ? port : std::nullopt;
    }

    struct NativeGuestPlan
    {
        silverfish::native_save_scope::GuestStart start;
        std::uint16_t port;
    };

    std::optional<NativeGuestPlan> parse_native_guest_plan(const NativeFields& fields)
    {
        const auto& value = fields.values;
        if ((fields.count != 9 && fields.count != 10) || !native_scope_id(value[3]) || !native_scope_id(value[4]) ||
            !silverfish::world_path::package(value[5])) return {};
        const auto port = loopback_port(value[6]);
        const auto seed = title_number<std::int32_t>(value[7]);
        const auto milliseconds = title_number<std::int64_t>(value[8]);
        constexpr auto max_ms = (std::numeric_limits<std::int64_t>::max)() / 10000;
        if (!port || !seed || !milliseconds || *milliseconds <= 0 || *milliseconds > max_ms) return {};
        std::optional<std::optional<std::int32_t>> static_seed;
        if (fields.count == 10)
        {
            if (value[9] == "-") static_seed.emplace();
            else if (const auto parsed = title_number<std::int32_t>(value[9])) static_seed.emplace(*parsed);
            else return {};
        }
        return NativeGuestPlan{{value[3], value[4], value[5], *seed, *milliseconds, static_seed}, *port};
    }

    NativeCommand classify_title_command(std::string_view payload)
    {
        if (payload.size() > 512) return NativeCommand::none;
        const auto fields = parse_native_command(payload);
        if (!fields || fields->count < 3) return NativeCommand::none;
        const auto action = fields->values[1];
        if (action == "native-title-menu-fixture" && fields->count <= 5 &&
            silverfish::native_title_menu::enabled()) return NativeCommand::title_menu_fixture;
        if (!coop_lua_registered && action == "native-map-package" && fields->count == 4 && fields->values[3] == "register")
            return NativeCommand::campaign_map_package;
        if (!native_scope_id(fields->values[2])) return NativeCommand::none;
        if (action == "native-host-resume" && fields->count == 6)
        {
            const auto name = fields->values[3];
            const auto map = fields->values[4];
            if (stock_generation(name) && silverfish::world_path::package(map) && loopback_port(fields->values[5]))
                return NativeCommand::host_resume;
        }
        if (action == "native-host-capture" && fields->count == 4 && stock_generation(fields->values[3]))
            return NativeCommand::host_capture;
        if (action == "native-host-zone" && fields->count == 5 && silverfish::world_path::package(fields->values[3]) &&
            silverfish::world_path::package(fields->values[4]))
            return NativeCommand::host_zone;
        if (action == "native-guest-join" && parse_native_guest_plan(*fields)) return NativeCommand::guest_join;
        if (action == "native-guest-rejoin" && fields->count == 8 && native_scope_id(fields->values[3]) &&
            native_scope_id(fields->values[4]) && native_scope_id(fields->values[5]) &&
            silverfish::world_path::package(fields->values[6]) && loopback_port(fields->values[7]))
            return NativeCommand::guest_rejoin;
        if (action == "native-guest-leave" && fields->count == 5 && native_scope_id(fields->values[3]) &&
            native_scope_id(fields->values[4])) return NativeCommand::guest_leave;
        if (fields->count != 3) return NativeCommand::none;
        if (action == "native-save-scope-select") return NativeCommand::title_select;
        if (action == "native-save-scope-release") return NativeCommand::title_release;
        if (action == "native-host-leave") return NativeCommand::host_leave;
        return NativeCommand::none;
    }

    void publish_native_title_status(std::int64_t ticket, std::int64_t sequence, std::string_view request,
        const std::optional<silverfish::native_title_entry::Rows>& rows,
        silverfish::native_save_scope::TitleResult result, bool stock_menu_observation = false)
    {
        const auto scope = silverfish::native_save_scope::selected_id();
        std::string prefix = "schema\t1\nseq\t" + std::to_string(sequence) + '\n';
        std::string body;
        if (silverfish::native_host_resume::active())
        {
            body = silverfish::native_host_resume::status_rows();
            body.append("native-save-scope\t").append(scope.empty() ? "-" : scope).append("\n");
        }
        else if (silverfish::native_guest_join::active())
        {
            body = silverfish::native_guest_join::status_rows();
            body.append("native-save-scope\t").append(scope.empty() ? "-" : scope).append("\n");
        }
        else if (rows && rows->startup)
        {
            body = "session\tidle\tready\t/Game/Classes/Maps/MainMenu_P\t0\t0\n";
            body.append("native-save-scope\t").append(scope.empty() ? "-" : scope).append("\n");
            body.append(rows->title).append("\n").append(*rows->startup).append("\n");
            body.append(silverfish::native_title_menu::status_rows(stock_menu_observation));
        }
        else
        {
            body = "session\tidle\topening\t/Game/Classes/Maps/MainMenu_P\t0\t0\n";
            body.append("native-save-scope\t").append(scope.empty() ? "-" : scope).append("\n");
        }
        auto status = std::make_shared<const std::string>(prefix + body);
        std::shared_ptr<const std::string> receipt;
        if (ticket)
        {
            prefix.append("ack\t").append(request).append(result.accepted ? "\taccepted\t" : "\terror\t");
            append_status_field(prefix, result.message);
            prefix.append("\n").append(body);
            prefix.append(result.mutated ? "native-title-scope-result\t1\n" : "native-title-scope-result\t0\n");
            receipt = std::make_shared<const std::string>(std::move(prefix));
        }
        std::scoped_lock lock(mutex, status_mutex);
        if (!native_title_attached) return;
        // An observer can reconcile a command that was claimed before its caller timed out.
        status_frame.swap(status);
        ++status_revision;
        native_title_needs_status.store(false, std::memory_order_release);
        if (ticket && ticket == active_ticket && state == State::running)
        {
            reply = std::move(receipt);
            state = State::replied;
            changed.notify_all();
        }
    }

    std::optional<ClockCommand> parse_clock_command(std::span<const std::string_view> fields,
                                                   NativeCommand action = NativeCommand::clock)
    {
        const auto expected = action == NativeCommand::clock_fixture ? guest_clock_fixture_action : guest_clock_action;
        if (fields.size() != 6 || fields[1] != expected || fields[2].empty() ||
            fields[2].size() > 128 || fields[4].empty()) return {};
        const auto sequence = unsigned_field(fields[3]);
        const auto milliseconds = unsigned_field(fields[5]);
        if (!sequence || !milliseconds) return {};
        return ClockCommand{fields[0], fields[2], fields[4], *sequence, *milliseconds};
    }

    std::int64_t guest_status_sequence(std::string_view frame, std::string_view map, std::string_view character = {})
    {
        constexpr std::string_view prefix = "schema\t1\nseq\t";
        if (!frame.starts_with(prefix)) return 0;
        frame.remove_prefix(prefix.size());
        const auto end = frame.find('\n');
        if (end == frame.npos) return 0;
        const auto sequence = unsigned_field(frame.substr(0, end));
        if (!sequence || *sequence == 0) return 0;
        frame.remove_prefix(end + 1);
        if (!frame.starts_with("ack\t")) return 0;
        const auto next = frame.find('\n');
        if (next == frame.npos) return 0;
        frame.remove_prefix(next + 1);
        constexpr std::string_view connected = "session\tclient\tconnected\t";
        if (!frame.starts_with(connected)) return 0;
        frame.remove_prefix(connected.size());
        if (frame.substr(0, frame.find('\t')) != map) return 0;
        if (character.empty()) return *sequence;
        const auto session_end = frame.find('\n');
        if (session_end == frame.npos) return 0;
        frame.remove_prefix(session_end + 1);
        constexpr std::string_view save_scope = "native-save-scope\t";
        if (!frame.starts_with(save_scope)) return 0;
        frame.remove_prefix(save_scope.size());
        return frame.substr(0, frame.find('\n')) == character ? *sequence : 0;
    }

    bool claim_native_command(std::int64_t ticket, NativeCommand action, bool prepared)
    {
        // WaitV1 and CloseV1 can retire an unclaimed ticket while we qualify
        // the seat. Claim only the exact ticket still waiting to run.
        std::unique_lock lock(mutex, std::try_to_lock);
        if (!lock || !attached || state != State::queued || active_ticket != ticket ||
            native_queued.load(std::memory_order_relaxed) != action) return false;
        native_queued.store(NativeCommand::none, std::memory_order_release);
        if (!prepared) return false;
        state = State::running;
        fast_queued.store(false, std::memory_order_release);
        return true;
    }

    void append_clock_row(std::string& frame, const silverfish::native_guest_clock::Report& report)
    {
        frame.append("native-guest-clock\t").append(report.map).append("\t").append(report.pawn).append("\t");
        frame.append(report.epoch).append("\t").append(std::to_string(report.sequence)).append("\t");
        frame.append(std::to_string(report.milliseconds)).append(report.hits ? "\tprojected\t" : "\tarmed\t");
        frame.append(std::to_string(report.hits)).append("\t");
        frame.append(report.hits ? std::to_string(report.original) : "-").push_back('\n');
    }

    void append_ordinary_clock_status(std::string& frame)
    {
        const auto report = silverfish::native_guest_clock::ordinary_report();
        if (!report || !guest_status_sequence(frame, report->map) || frame.size() > reply_limit - 1024) return;
        if (!frame.ends_with('\n')) frame.push_back('\n');
        append_clock_row(frame, *report);
    }

    std::int64_t resident_status_sequence(std::string_view frame);

    void dispatch_clock_fixture(std::int64_t ticket, std::span<const std::string_view> fields,
                                std::string_view snapshot, RC::Unreal::UEngine* engine)
    {
        namespace clock = silverfish::native_guest_clock;
        const auto request = parse_clock_command(fields, NativeCommand::clock_fixture);
        const auto sequence = resident_status_sequence(snapshot);
        if (!claim_native_command(ticket, NativeCommand::clock_fixture, request.has_value() && sequence > 0)) return;

        const auto matches = [&request](const clock::Report& report) {
            return report.map == request->map && report.epoch == request->epoch &&
                report.sequence == request->sequence && report.milliseconds == request->milliseconds;
        };
        std::string_view refusal = "guest_clock_fixture_exact_sample_required";
        std::string output{"native-guest-clock-reply\t1\t"};
        output.append(request->id).append("\t").append(std::to_string(sequence));
        if (const auto armed = clock::ordinary_report(); armed && matches(*armed))
        {
            const auto proof = clock::run_ordinary_fixture(silverfish::native_title_startup::command_world(engine),
                request->epoch, request->map, request->sequence);
            refusal = proof.refusal;
            if (refusal.empty())
            {
                const auto projected = clock::ordinary_report();
                const bool safe_text = !proof.text.empty() && proof.text.size() <= 512 &&
                    std::ranges::none_of(proof.text, [](unsigned char ch) { return ch < 32 || ch == 127; });
                if (projected && matches(*projected) && projected->hits == armed->hits + 1 &&
                    proof.saved_ticks_before == proof.saved_ticks_after && safe_text)
                {
                    output.append("\taccepted\tstock guest time widget verified\n");
                    append_clock_row(output, *projected);
                    output.append("native-guest-clock-widget\t").append(std::to_string(proof.saved_ticks_before))
                        .append("\t").append(std::to_string(proof.saved_ticks_after)).append("\t").append(proof.text).push_back('\n');
                }
                else refusal = "guest_clock_fixture_readback_unavailable";
            }
        }
        if (!refusal.empty()) output.append("\terror\t").append(refusal).push_back('\n');
        publish_reply_frame(ticket, std::make_shared<const std::string>(std::move(output)));
    }

    void dispatch_native_clock(std::int64_t ticket, std::span<const std::string_view> fields, std::string_view snapshot,
                               RC::Unreal::UEngine* engine, bool native_guest_owner)
    {
        const auto request = parse_clock_command(fields);
        const auto sequence = request ? guest_status_sequence(snapshot, request->map) : 0;
        namespace clock = silverfish::native_guest_clock;
        const auto prepared = sequence && !native_guest_owner ? clock::prepare_refresh(request->epoch, request->map, request->sequence,
            request->milliseconds) : std::nullopt;
        const auto receipt_sequence = native_guest_owner ? resident_status_sequence(snapshot) : sequence;
        const bool native = native_guest_owner ? request.has_value() && receipt_sequence > 0 : prepared.has_value();
        if (!claim_native_command(ticket, NativeCommand::clock, native)) return;

        std::string_view refusal;
        std::optional<clock::Report> report;
        if (native_guest_owner)
        {
            refusal = sequence ? clock::apply_ordinary(silverfish::native_title_startup::command_world(engine),
                request->epoch, request->map, request->sequence, request->milliseconds) : "guest_clock_exact_client_unavailable";
            if (refusal.empty()) report = clock::ordinary_report();
        }
        else
        {
            refusal = prepared->refusal;
            if (refusal.empty() && clock::apply_refresh(*prepared))
                report = clock::Report{prepared->epoch, prepared->map, prepared->pawn, prepared->sequence, prepared->milliseconds, 0, 0};
        }
        if (refusal.empty() && !report) refusal = "guest_clock_lease_readback_unavailable";
        std::string output{"native-guest-clock-reply\t1\t"};
        output.append(request->id).append("\t").append(std::to_string(receipt_sequence));
        if (report)
        {
            output.append("\taccepted\tauthenticated guest clock projection armed\n");
            append_clock_row(output, *report);
        }
        else output.append("\terror\t").append(refusal).append("\n");
        const bool published = publish_reply_frame(ticket, std::make_shared<const std::string>(std::move(output)));
        if (!published || !fast_profile_enabled()) return;
        if (!refusal.empty())
        {
            ++clock_profile.refused;
            return;
        }
        ++clock_profile.accepted;
        clock_profile.id = request->id;
        clock_profile.map = report->map;
        clock_profile.pawn = report->pawn;
        clock_profile.epoch = report->epoch;
        clock_profile.clock_sequence = report->sequence;
        clock_profile.status_sequence = receipt_sequence;
    }

    std::int64_t health_status_sequence(std::span<const std::string_view> fields, std::string_view snapshot)
    {
        return fields.size() >= 9 && fields[1] == guest_health_action && !fields[5].empty()
            ? guest_status_sequence(snapshot, fields[2], fields[5]) : 0;
    }

    void dispatch_native_health(std::int64_t ticket, std::span<const std::string_view> fields,
                                std::string_view snapshot, bool native_guest_owner)
    {
        const auto sequence = health_status_sequence(fields, snapshot);
        const auto receipt_sequence = native_guest_owner ? resident_status_sequence(snapshot) : sequence;
        namespace health = silverfish::native_guest_health;
        auto prepared = sequence && !native_guest_owner ? health::prepare(fields) : std::nullopt;
        const bool eligible = native_guest_owner ? fields.size() >= 9 && receipt_sequence > 0 : prepared.has_value();
        if (!claim_native_command(ticket, NativeCommand::health, eligible)) return;

        if (native_guest_owner && sequence) prepared = health::prepare(fields, true);
        const auto result = prepared ? health::apply(*prepared) : std::nullopt;
        std::string output{"native-guest-health-reply\t1\t"};
        output.append(fields[0]).append("\t").append(std::to_string(receipt_sequence));
        for (const auto value : fields.subspan(2, 5)) output.append("\t").append(value);
        if (result) output.append("\taccepted\tstock co-op guest health projected").append(*result);
        else output.append(prepared ? "\terror\tThe stock health view failed readback\n"
                                    : "\terror\tThe connected guest health view refused the sample\n");
        const auto receipt = std::make_shared<const std::string>(std::move(output));
        const bool published = publish_reply_frame(ticket, receipt);
        if (published && result && fast_profile_enabled())
        {
            constexpr std::size_t samples = 24;
            if (health_profile.size() >= samples) health_profile.pop_front();
            health_profile.push_back(receipt);
        }
    }

    std::int64_t resident_status_sequence(std::string_view frame)
    {
        constexpr std::string_view prefix = "schema\t1\nseq\t";
        if (!frame.starts_with(prefix)) return 0;
        frame.remove_prefix(prefix.size());
        return unsigned_field(frame.substr(0, frame.find('\n'))).value_or(0);
    }

    void append_loot_columns(std::string& output, std::initializer_list<std::string_view> columns);

    void append_resident_dream(std::string& frame, const observation::Snapshot& connection,
        std::string_view scope, bool hosting)
    {
        if (connection.pawns.empty()) return;
        const auto& map = connection.map;
        const auto& pawn = connection.pawns.front().name;
        const auto bit = [](bool value) -> std::string_view { return value ? "1" : "0"; };
        const auto terminal = silverfish::native_nothing_return::observe_resident(connection, scope, hosting);
        const auto stone = silverfish::native_black_stone::observe_resident(connection, scope, hosting);
        const auto guard = silverfish::native_zone::observe_resident_dream(connection, scope);
        if (terminal)
        {
            const bool ready = terminal->installed && terminal->armed && terminal->fresh;
            constexpr std::string_view volume =
                "KillVolume_BP_C /Game/Classes/Maps/Dreams/Nothing_P.Nothing_P:PersistentLevel.KillVolume_BP_C_0";
            append_loot_columns(frame, {"native-dream-isolation", ready ? "ready" : "blocked",
                map, "KillVolume_BP_C_0", terminal->status, "0"});
            append_loot_columns(frame, {"native-nothing-return", map, bit(terminal->installed), bit(terminal->armed),
                bit(terminal->fresh), terminal->status, terminal->requested ? pawn : "-", terminal->requested ? volume : "-"});
        }
        else if (guard)
            append_loot_columns(frame, {"native-dream-isolation", guard->ready ? "ready" : "blocked",
                map, guard->actor, guard->status, bit(guard->early_requested)});
        if (stone)
            append_loot_columns(frame, {"native-black-stone", map, bit(stone->installed), bit(stone->armed), bit(stone->fresh),
                stone->status, stone->guid, stone->entry, stone->guid.empty() ? "-" : pawn});
    }

    void append_native_pawn_rows(std::string& frame, const silverfish::session_observation::Snapshot& snapshot)
    {
        for (const auto& pawn : snapshot.pawns)
        {
            frame.append("pawn\t").append(pawn_slot(pawn.guest_slot)).push_back('\t');
            append_status_field(frame, pawn.name);
            frame.push_back('\t');
            if (pawn.health) silverfish::local_bridge::append_status_number(frame, *pawn.health);
            else frame.push_back('-');
            for (double value : {pawn.x, pawn.y, pawn.z})
            {
                frame.push_back('\t');
                silverfish::local_bridge::append_status_number(frame, value);
            }
            frame.push_back('\t');
            append_status_field(frame, pawn.controller_name);
            frame.push_back('\t');
            silverfish::local_bridge::append_status_number(frame, pawn.max_health);
            frame.push_back('\n');
        }
    }

#include "resident_footsteps_bridge.cpp.inc"
#include "resident_avatar_wire.cpp.inc"

    bool resident_title_unowned(const std::optional<silverfish::native_title_entry::Input>& title)
    {
        return title && !silverfish::native_save_scope::active() &&
            !silverfish::native_host_resume::active() && !silverfish::native_host_resume::ordinary_active() &&
            !silverfish::native_guest_join::active() && !silverfish::native_stock_creator::active();
    }

    // Opening from the worker only reserves a role. Requalify the same title
    // on the game thread before it can submit a gameplay command.
    bool tick_selectable_resident_title(RC::Unreal::UEngine* engine)
    {
        if (!native_selectable_requested() || !native_dispatch_installed.load(std::memory_order_acquire))
            return false;
        const auto now = BridgeClock::now();
        bool pending{};
        {
            std::lock_guard lock(mutex);
            if (!runtime_initialized || coop_lua_registered || !resident_status_enabled || native_title_attached ||
                native_title_retiring.load(std::memory_order_relaxed) ||
                native_resident_owner != ResidentOwner::none || native_resident_retiring)
                return false;
            pending = native_resident_pending != ResidentOwner::none;
        }
        if (!pending && now < native_resident_next_sample) return true;

        const auto title = silverfish::native_title_startup::command_context(engine);
        const bool available = resident_title_unowned(title);
        const auto sequence = native_resident_sequence + 1;
        const auto rows = available && !pending ? silverfish::native_title_entry::rows(*title, sequence) : std::nullopt;

        std::scoped_lock lock(mutex, status_mutex);
        if (!runtime_initialized || coop_lua_registered || !resident_status_enabled) return false;
        if (native_resident_pending != ResidentOwner::none)
        {
            if (!available || title->world != native_resident_title.world.Get() ||
                title->controller != native_resident_title.controller.Get())
            {
                detach_worker(true);
                return true;
            }
            native_resident_owner = std::exchange(native_resident_pending, ResidentOwner::none);
            native_resident_title = {};
            native_resident_next_sample = {};
            return false;
        }
        if (attached) return true;
        native_resident_next_sample = now + resident_status_period;
        if (pending) return true;
        if (!rows || !rows->startup)
        {
            native_resident_title = {};
            status_frame.reset();
            return true;
        }
        if (native_resident_title.world.Get() != title->world ||
            native_resident_title.controller.Get() != title->controller ||
            now >= native_resident_title.expiry)
            native_resident_title = {title->world, title->controller, sequence, sequence, {}};
        native_resident_title.last = sequence;
        native_resident_title.expiry = now + resident_title_lifetime;
        native_resident_sequence = sequence;
        std::string frame = "schema\t1\nseq\t" + std::to_string(sequence) +
            "\nsession\tidle\tready\t/Game/Classes/Maps/MainMenu_P\t0\t0\nnative-save-scope\t-\n"
            "native-resident-title-status\t1\n";
        frame.append(rows->title).append("\n").append(*rows->startup).push_back('\n');
        status_frame = std::make_shared<const std::string>(std::move(frame));
        ++status_revision;
        return true;
    }

    namespace wallets = silverfish::resident_wallet;
    thread_local wallets::Wallet resident_wallet_state;

    struct ResidentHostReputation
    {
        RC::Unreal::FWeakObjectPtr world, save;
        BridgeClock::time_point next_refresh;
        std::string row;
    };
    thread_local ResidentHostReputation resident_host_reputation;

    void append_resident_host_reputation(std::string& frame, const observation::HostRoster& roster,
        RC::Unreal::UObject* save, std::string_view scope, BridgeClock::time_point now)
    {
        auto* world = roster.world;
        auto& publication = resident_host_reputation;
        if (publication.world.Get() != world || publication.save.Get() != save)
            publication = {world, save, {}, {}};
        if (now >= publication.next_refresh)
        {
            publication.next_refresh = now + std::chrono::milliseconds{250};
            std::string row;
            const auto flags = reputation::read_flags(save);
            const auto bonuses = flags ? reputation::read_bonuses(world, save) : std::nullopt;
            if (flags && bonuses)
            {
                row = "native-resident-reputation\t";
                if (flags->empty()) row.push_back('-');
                for (const auto& flag : *flags)
                {
                    if (row.back() != '\t') row.push_back(',');
                    row.append(flag.name).append(":").append(std::to_string(flag.points));
                }
                row.push_back('\t');
                if (bonuses->empty()) row.push_back('-');
                for (const auto& bonus : *bonuses)
                {
                    if (row.back() != '\t') row.push_back(',');
                    row.append(std::to_string(bonus.faction)).append(":").append(std::to_string(bonus.points));
                }
                row.push_back('\n');
            }
            silverfish::native_host_guest_save::refresh_personal_effects(roster, save, scope,
                !row.empty() && row != publication.row);
            publication.row = std::move(row);
        }
        frame.append(publication.row);
    }

    bool retire_resident_role(ResidentOwner role, const std::optional<silverfish::native_title_entry::Input>& title)
    {
        if (native_selectable_requested() && !resident_title_unowned(title)) return false;
        native_resident_ack.clear();
        std::lock_guard lock(mutex);
        if (native_resident_owner != role || !native_resident_retiring) return false;
        native_resident_owner = ResidentOwner::none;
        native_resident_retiring = false;
        resident_wallet_state.reset();
        resident_host_reputation = {};
        if (native_selectable_requested()) native_resident_next_sample = {};
        return true;
    }

    void append_pause_offer(std::string& frame, std::string_view role,
        const silverfish::native_session_exit_input::PauseOffer& offer)
    {
        frame.append("native-coop-pause\t").append(role).append("\t").append(offer.token)
            .append(offer.press ? "\trequested\t" : "\tarmed\t")
            .append(std::to_string(offer.press)).push_back('\n');
    }

    namespace door = silverfish::native_stock_door;
    namespace power = silverfish::native_stock_power;
    namespace door_input = silverfish::native_interaction_input;
    namespace loot = silverfish::shared_loot;
    namespace escrow = silverfish::loot_escrow;
    namespace world_loot = silverfish::native_guest_drop_projection;
    namespace personal_use = silverfish::native_transport;
    namespace cooked_meal = silverfish::native_guest_consumable;
    namespace weapon_input = silverfish::native_guest_primary_input;
    namespace board_view = silverfish::stock_board_view;
    namespace shop_view = silverfish::native_shop_view;
    namespace journal = silverfish::native_stock_quest_journal;

    void append_resident_board_menu(std::string& frame, const observation::Snapshot& connection, std::string_view visit,
        std::string open_event = {})
    {
        static thread_local RC::Unreal::FWeakObjectPtr world;
        static thread_local std::string pending;
        if (world.Get() != connection.world)
        {
            world = connection.world;
            pending.clear();
        }
        if (!open_event.empty()) pending = std::move(open_event);
        if (const auto menu = door_input::resident_stock_board_menu(connection))
        {
            auto event = board_view::begin(connection.world, connection.pawns.front().actor,
                menu->actor, visit, 0, menu->menu);
            if (!event.empty()) pending = std::move(event);
        }
        auto action = board_view::take_event(connection.world);
        if (!action.empty()) pending = std::move(action);
        auto rows = board_view::rows(connection.world);
        if (rows.empty() || (!pending.empty() && silverfish::local_bridge::queue_input(pending))) pending.clear();
        frame.append(rows);
    }

    bool resident_shop_enabled()
    {
        static const bool enabled = environment_enabled(L"SILVERFISH_COOP_NATIVE_SHOP_VIEW");
        return enabled;
    }

    void append_resident_barter_menu(std::string& frame, const observation::Snapshot& seat)
    {
        namespace barter = silverfish::native_npc_barter_view;
        static thread_local RC::Unreal::FWeakObjectPtr world;
        static thread_local std::string pending;
        if (world.Get() != seat.world)
        {
            world = seat.world;
            pending.clear();
        }
        barter::observe(seat);
        if (pending.empty())
        {
            pending = barter::take_event(seat.world);
            if (pending.ends_with('\n')) pending.pop_back();
        }
        if (pending.size() > input_limit || (!pending.empty() && silverfish::local_bridge::queue_input(pending)))
            pending.clear();
        frame.append(barter::rows(seat.world));
    }

    void append_resident_shop_menu(std::string& frame, const observation::Snapshot& seat, std::string_view visit,
        std::string open_event)
    {
        static thread_local RC::Unreal::FWeakObjectPtr world;
        static thread_local std::string pending;
        if (world.Get() != seat.world)
        {
            world = seat.world;
            pending.clear();
        }
        if (!open_event.empty()) pending = std::move(open_event);
        if (const auto menu = door_input::resident_stock_shop_menu(seat))
        {
            auto event = shop_view::begin(seat.world, seat.pawns.front().actor, menu->actor, visit, menu->menu);
            if (!event.empty()) pending = std::move(event);
        }
        if (pending.empty()) pending = shop_view::take_event(seat.world);
        auto rows = shop_view::rows(seat.world);
        if (!pending.empty() && silverfish::local_bridge::queue_input(pending)) pending.clear();
        frame.append(rows);
    }

    struct ResidentDoor
    {
        std::string actor;
        RC::Unreal::FWeakObjectPtr streamed_occurrence;
        std::optional<door::Outcome> pose;
        std::uint64_t version{};
        std::optional<bool> pending;
        BridgeClock::time_point expires, stream_retry;
        bool awaiting_stream{};
        std::optional<std::array<door::Outcome, 2>> endpoints;
    };

    struct ResidentDoorScope
    {
        RC::Unreal::FWeakObjectPtr world, driver, pawn, save;
        std::vector<ResidentDoor> doors;
        std::size_t stream_cursor{};
    };
    thread_local ResidentDoorScope resident_doors;

    struct ResidentPower
    {
        std::string actor;
        std::optional<power::State> state;
        std::uint64_t version{}, pending{};
        BridgeClock::time_point expires;
        std::optional<RC::Unreal::FWeakObjectPtr> streamed_occurrence;
    };
    thread_local std::vector<ResidentPower> resident_power;
    thread_local std::deque<ResidentPower> resident_retained_power;
    struct RetiredPower
    {
        std::string actor;
        std::uint64_t version;
    };
    thread_local std::deque<RetiredPower> resident_retired_power;

    struct ResidentPowerReceipt
    {
        RC::Unreal::FWeakObjectPtr world, driver, connection, pawn, save;
        std::string operation, actor;
        bool powered{};
        std::optional<power::State> state;
        std::uint64_t version{};
        std::string error{"stock_switch_unavailable"};
        RC::Unreal::FWeakObjectPtr latch, door;
        BridgeClock::time_point latch_deadline{};
    };
    // As with other resident receipts, keep a bounded in-memory retry window.
    thread_local std::deque<ResidentPowerReceipt> resident_power_receipts;
    thread_local bool pending_latches{};

    struct ResidentCrateRoll
    {
        RC::Unreal::FWeakObjectPtr world, pawn, save;
        std::string session, visit, crate, receipt, error;
        std::uint64_t sequence{};
        BridgeClock::time_point expiry;
        bool sent{}, delivered{}, needs_lid{};
        RC::Unreal::FWeakObjectPtr vehicle;
        std::optional<double> lid_roll;
        BridgeClock::time_point lid_probe_started{};
        std::optional<double> lid_probe;
    };
    thread_local std::deque<ResidentCrateRoll> resident_crate_rolls;
    thread_local std::uint64_t resident_early_stock_checked{};
    struct ResidentHostDropView
    {
        std::string session, visit, scope, map;
    };
    thread_local ResidentHostDropView resident_host_drop_view;
    struct PublishedDropMotion
    {
        world_loot::ResidentOwnedMotion sample;
        BridgeClock::time_point sent;
        BridgeClock::time_point held_report;
    };
    thread_local std::map<std::string, PublishedDropMotion> resident_drop_motion;

    namespace resident_ladder { void clear_guest(); }

    void clear_resident_stock_interactions()
    {
        clear_resident_footsteps();
        resident_doors = {};
        resident_power.clear();
        resident_retained_power.clear();
        resident_retired_power.clear();
        resident_power_receipts.clear();
        pending_latches = false;
        power::clear_scope();
        silverfish::native_anomaly_fields::clear_ordinary_breakables();
        silverfish::native_anomaly_fields::clear_ordinary_acid();
        silverfish::native_anomaly_fields::clear_ordinary_fixed();
        silverfish::native_anomaly_fields::clear_ordinary_mobile_effects();
        silverfish::native_anomaly_fields::clear_ordinary_traps();
        resident_crate_rolls.clear();
        resident_early_stock_checked = 0;
        resident_ladder::clear_guest();
        silverfish::native_stock_prop_motion::clear_ordinary_guest();
        silverfish::native_guest_item::retire_inventory_layout();
        personal_use::retire_resident_personal_use();
        personal_use::retire_resident_inventory_drops();
        silverfish::stock_enemy_drops::clear_ordinary_drops();
        personal_use::retire_resident_transport();
        resident_host_drop_view = {};
        resident_drop_motion.clear();
        cooked_meal::retire_resident_cooked_meals();
        shop_view::clear_ordinary();
        weapon_input::retire_resident_shots();
        silverfish::native_host_dig::retire_resident_dig();
        world_loot::clear_resident_scope();
        silverfish::native_guest_item::retire_resident_throwables();
        silverfish::native_authored_pickup::maintain_resident_previews(nullptr);
        silverfish::resident_critter::clear();
        door::clear_scope();
        door_input::clear_resident_interaction();
        silverfish::native_resident_sewer::clear_guest();
    }

    door::Seat resident_door_seat(const silverfish::session_observation::Snapshot& session,
                                 RC::Unreal::UObject* save)
    {
        const auto pawn = session.pawns.front().actor;
        if (resident_doors.world.Get() != session.world || resident_doors.driver.Get() != session.driver ||
            resident_doors.pawn.Get() != pawn || resident_doors.save.Get() != save)
        {
            clear_resident_stock_interactions();
            resident_doors = {session.world, session.driver, pawn, save};
        }
        silverfish::native_authored_pickup::maintain_resident_previews(session.world);
        const door::Seat seat{session.world, session.driver, session.server_connection, session.controller, pawn, save};
        if (seat.server) door::maintain_guest_previews(seat);
        return seat;
    }

    ResidentDoor* track_resident_door(std::string_view actor, RC::Unreal::UObject* occurrence)
    {
        const bool streamed = actor.starts_with("stream:");
        if (streamed && !occurrence) return nullptr;
        auto& rows = resident_doors.doors;
        if (auto found = std::ranges::find(rows, actor, &ResidentDoor::actor); found != rows.end())
        {
            if (streamed && found->streamed_occurrence.Get() != occurrence)
            {
                found->streamed_occurrence = occurrence;
                found->pose.reset();
                found->pending.reset();
                found->endpoints.reset();
            }
            found->awaiting_stream = false;
            return &*found;
        }
        if (rows.size() >= door::max_observed_doors)
        {
            const auto absent = std::ranges::find_if(rows, &ResidentDoor::awaiting_stream);
            if (absent == rows.end()) return nullptr;
            rows.erase(absent);
        }
        auto& row = rows.emplace_back(ResidentDoor{std::string{actor}});
        if (streamed) row.streamed_occurrence = occurrence;
        return &row;
    }

    void record_door_pose(const door::Seat& seat, ResidentDoor& row, const door::Outcome& outcome, std::uint64_t version)
    {
        row.pose = outcome;
        row.version = std::max(version, row.version + 1);
        if (!seat.server && row.actor.starts_with("stream:"))
            row.endpoints = door::streamed_endpoints(seat, row.streamed_occurrence.Get(), outcome);
    }

    void append_door_outcome(std::string& frame, std::string_view area, std::string_view actor,
                            const door::Outcome& pose, std::uint64_t version = 0)
    {
        frame.append("native-stock-door\t").append(area).push_back('\t');
        append_status_field(frame, actor);
        frame.append(pose.locked ? "\t1" : "\t0").append(pose.broken ? "\t1" : "\t0")
            .append(pose.open ? "\t1" : "\t0");
        for (const auto* part : {&pose.rotation, &pose.location, &pose.panel_location, &pose.knob_location})
            for (const auto value : *part)
            {
                frame.push_back('\t');
                silverfish::local_bridge::append_status_number(frame, value);
            }
        frame.push_back('\t');
        frame.append(std::to_string(pose.collision));
        if (version) frame.append("\t").append(std::to_string(version));
        frame.push_back('\n');
    }

    void append_resident_doors(std::string& frame, const door::Seat& seat, std::string_view area,
                               std::uint64_t sequence, BridgeClock::time_point now)
    {
        auto& rows = resident_doors.doors;
        const auto retain_pose = [&](const ResidentDoor& row) {
            return !seat.server && row.pose && !row.pose->locked && !row.pose->broken;
        };
        std::erase_if(rows, [&](const auto& row) {
            return row.actor.starts_with("stream:") && !row.streamed_occurrence.Get() && !retain_pose(row);
        });
        if (!seat.server)
            door::observe_host(seat, door::max_observed_doors - rows.size() +
                std::ranges::count_if(rows, &ResidentDoor::awaiting_stream),
                [&](std::string_view actor, RC::Unreal::UObject* occurrence, const door::Outcome& pose) {
                    auto* row = track_resident_door(actor, occurrence);
                    if (!row) return false;
                    record_door_pose(seat, *row, pose, sequence);
                    return true;
                });
        for (auto& row : rows)
        {
            if (row.actor.starts_with("stream:"))
            {
                auto* occurrence = row.streamed_occurrence.Get();
                if (!door::streamed_actor_visible(seat, occurrence))
                {
                    row.pending.reset();
                    row.awaiting_stream = retain_pose(row);
                    if (!row.awaiting_stream) row.pose.reset();
                    continue;
                }
                if (!seat.server && row.endpoints && !door::unlocked_hinge(occurrence))
                {
                    row.endpoints.reset();
                    if (auto actual = door::read(seat, row.actor)) record_door_pose(seat, row, *actual, sequence);
                }
                if (!seat.server && !row.pose && !row.pending)
                {
                    RC::Unreal::UObject* current{};
                    if (auto actual = door::read(seat, row.actor, nullptr, &current); actual && current == occurrence)
                    {
                        record_door_pose(seat, row, *actual, sequence);
                    }
                }
            }
            if (row.pending)
            {
                if (now >= row.expires) row.pending.reset();
                else if (auto actual = door::settled(seat, row.actor, *row.pending))
                {
                    record_door_pose(seat, row, *actual, sequence);
                    row.pending.reset();
                }
            }
        }
        if (!seat.server && !rows.empty())
        {
            // Pace exact lookups for unloaded levels. Round-robin selection
            // leaves later doors a chance to return even when earlier rooms stay unloaded.
            auto& cursor = resident_doors.stream_cursor;
            for (std::size_t scanned = 0, attempts = 0; scanned < rows.size() && attempts < 4; ++scanned)
            {
                auto& row = rows[cursor++ % rows.size()];
                if (!row.awaiting_stream || !row.pose || now < row.stream_retry) continue;
                ++attempts;
                row.stream_retry = now + std::chrono::milliseconds{500};
                RC::Unreal::UObject* occurrence{};
                if (auto actual = door::restore_streamed_hinge(seat, row.actor, *row.pose, occurrence))
                {
                    row.streamed_occurrence = occurrence;
                    row.awaiting_stream = false;
                    record_door_pose(seat, row, *actual, sequence);
                }
            }
        }
        for (const auto& row : rows)
            if (row.pose) append_door_outcome(frame, area, row.actor, *row.pose, seat.server ? 0 : row.version);
    }

    constexpr std::size_t resident_power_limit = 240;
    // Ticket, action, guest pawn, character, device, desired state, operation and map.
    constexpr std::size_t resident_power_report_fields = 8;
    constexpr std::size_t resident_power_project_limit = 8;

    ResidentPower* track_resident_power(std::string_view name, RC::Unreal::UObject* streamed = nullptr)
    {
        const auto current = std::ranges::find(resident_power, name, &ResidentPower::actor);
        if (current == resident_power.end() && resident_power.size() >= resident_power_limit) return nullptr;
        auto& row = current == resident_power.end() ? resident_power.emplace_back(ResidentPower{std::string{name}}) : *current;
        if (streamed && (!row.streamed_occurrence || row.streamed_occurrence->Get() != streamed))
        {
            row.streamed_occurrence = streamed;
            row.state.reset();
            row.pending = 0;
        }
        return &row;
    }

    ResidentPower* publish_resident_host_power(std::string_view actor, const power::State& state, std::uint64_t version)
    {
        auto* row = track_resident_power(actor);
        if (!row) return nullptr;
        const auto retained = std::ranges::find(resident_retained_power, actor, &ResidentPower::actor);
        if (retained != resident_retained_power.end())
        {
            row->version = std::max(row->version, retained->version);
            resident_retained_power.erase(retained);
        }
        const auto retired = std::ranges::find(resident_retired_power, actor, &RetiredPower::actor);
        if (retired != resident_retired_power.end())
        {
            row->version = std::max(row->version, retired->version);
            resident_retired_power.erase(retired);
        }
        if (row->state != state)
        {
            row->state = state;
            row->version = std::max(version, row->version + 1);
        }
        return row;
    }

    void release_power_preview(std::uint64_t sequence)
    {
        for (auto& row : resident_power)
            if (row.pending == sequence) row.pending = 0;
    }

    std::string_view lamp_condition(power::LampCondition lamp)
    {
        switch (lamp)
        {
            case power::LampCondition::intact: return "intact";
            case power::LampCondition::broken: return "broken";
            case power::LampCondition::removed: return "removed";
            default: return "-";
        }
    }

    void append_power_state(std::string& frame, std::string_view area, std::string_view actor,
                            const power::State& state, std::uint64_t version = 0,
                            std::string_view tag = "native-stock-switch")
    {
        frame.append(tag).append("\t").append(area).push_back('\t');
        append_status_field(frame, actor);
        frame.append(state.powered ? "\t1" : "\t0").append("\t0\t0\t0\t-\t-");
        if (const auto lamp = lamp_condition(state.lamp); lamp != "-")
            frame.append("\t").append(lamp);
        else if (!state.media.empty())
        {
            frame.append("\tmedia=");
            append_status_field(frame, state.media);
            if (state.media_origin_ms)
                frame.append("\tt=").append(std::to_string(state.media_origin_ms));
        }
        if (version)
            frame.append("\tv=").append(std::to_string(version));
        frame.push_back('\n');
    }

    void record_power_result(ResidentPowerReceipt& receipt, const power::Result& result, std::uint64_t version)
    {
        if (!result.reason.empty()) receipt.error = result.reason;
        if (result.state)
        {
            receipt.error = "stock_switch_unavailable";
            if (auto* cache = publish_resident_host_power(receipt.actor, *result.state, version))
            {
                receipt.state = result.state;
                receipt.version = cache->version;
                receipt.error.clear();
            }
        }
    }

    void settle_pending_latches(const door::Seat& seat, std::uint64_t version)
    {
        if (!pending_latches) return;
        pending_latches = false;
        const auto now = BridgeClock::now();
        for (auto& receipt : resident_power_receipts)
        {
            if (receipt.latch_deadline == BridgeClock::time_point{}) continue;
            if (now >= receipt.latch_deadline || receipt.world.Get() != seat.world || receipt.driver.Get() != seat.driver)
                receipt.error = "stock_switch_toggle_unverified";
            else
            {
                const auto result = power::confirm_latch(seat, receipt.actor, receipt.powered,
                    receipt.latch.Get(), receipt.door.Get());
                if (result.pending_latch)
                {
                    pending_latches = true;
                    continue;
                }
                record_power_result(receipt, result, version);
            }
            receipt.latch_deadline = {};
        }
    }

    void append_resident_power(std::string& frame, const door::Seat& seat, std::string_view area,
                               std::uint64_t sequence)
    {
        if (seat.server)
        {
            power::maintain_guest(seat);
            std::erase_if(resident_power, [&](const auto& row) {
                return row.streamed_occurrence && !door::streamed_actor_visible(seat, row.streamed_occurrence->Get()) &&
                    power::retire_presentation(seat, row.actor);
            });
        }
        else
        {
            settle_pending_latches(seat, sequence);
            power::observe_host(seat, [&](std::string_view actor, const std::optional<power::State>& state,
                                           bool retain_device)
            {
                if (state) return publish_resident_host_power(actor, *state, sequence) != nullptr;
                const auto row = std::ranges::find(resident_power, actor, &ResidentPower::actor);
                if (row == resident_power.end()) return true;
                const auto path = actor.substr(actor.find(' ') + 1);
                if (retain_device && row->state && path.substr(0, path.find('.')) != area)
                {
                    if (resident_retained_power.size() >= resident_power_limit) resident_retained_power.pop_front();
                    resident_retained_power.push_back(std::move(*row));
                }
                else if (row->state && row->state->lamp < power::LampCondition::broken)
                {
                    // Unloading a retained device or aging it out of the roster
                    // does not revoke its last confirmed state.
                    if (resident_retired_power.size() >= resident_power_limit) resident_retired_power.pop_front();
                    resident_retired_power.push_back({row->actor, std::max(sequence, row->version)});
                }
                resident_power.erase(row);
                return true;
            }, [](std::string_view actor) -> std::optional<power::State> {
                const auto row = std::ranges::find(resident_retained_power, actor, &ResidentPower::actor);
                return row != resident_retained_power.end() && row->state &&
                    row->state->lamp < power::LampCondition::broken ? row->state : std::nullopt;
            });
            for (const auto& row : resident_retired_power)
            {
                frame.append("native-stock-switch-retired\t").append(area).push_back('\t');
                append_status_field(frame, row.actor);
                frame.push_back('\t');
                frame.append(std::to_string(row.version)).push_back('\n');
            }
        }
        for (const auto& row : resident_power)
            if (row.state) append_power_state(frame, area, row.actor, *row.state, row.version);
        if (!seat.server)
        {
            auto room = resident_power_limit - resident_power.size();
            for (auto row = resident_retained_power.rbegin(); room && row != resident_retained_power.rend(); ++row, --room)
                append_power_state(frame, area, row->actor, *row->state, row->version, "native-stock-switch-retained");
        }
    }

    std::string resident_input_prefix(std::string_view action,
        const silverfish::native_guest_join::OrdinaryVisit& visit, std::string_view pawn)
    {
        std::string row{action};
        for (const auto field : {visit.session, visit.visit, visit.scope, visit.map, pawn})
        {
            row.push_back('\t');
            append_status_field(row, field);
        }
        row.push_back('\t');
        return row;
    }

    void publish_resident_terminal_power(const door::Seat& seat,
        const silverfish::native_guest_join::OrdinaryVisit& visit, std::string_view pawn)
    {
        namespace terminal = silverfish::native_datasilo_lift;
        terminal::observe_lab_terminal(seat.world, seat.pawn, seat.save, true);
        if (const auto pending = terminal::pending_lab_terminal_power())
        {
            const auto serial = std::to_string(pending->sequence);
            auto row = resident_input_prefix("native-resident-stock-switch-press", visit, pawn);
            row.append(serial).append("\tstock-switch-state:").append(serial)
                .append(pending->powered ? ":1:" : ":0:").append(terminal::lab_terminal_actor).push_back('\n');
            if (!silverfish::local_bridge::queue_input(std::move(row))) return;
            terminal::consume_lab_terminal_power(pending->sequence);
            if (auto* cache = track_resident_power(terminal::lab_terminal_actor))
            {
                cache->pending = pending->sequence;
                cache->expires = BridgeClock::now() + std::chrono::seconds{4};
            }
        }
        if (const auto current = terminal::lab_terminal_power(seat.world))
            if (auto* cache = track_resident_power(terminal::lab_terminal_actor)) cache->state = power::State{*current};
    }

#include "resident_ladder_bridge.cpp.inc"

    void publish_resident_inventory_drop(const silverfish::session_observation::Snapshot& connection,
        RC::Unreal::UObject* save, std::string_view host_scope, std::string row)
    {
        for (int count = 0; count < 4; ++count)
        {
            const auto drop = personal_use::observe_resident_inventory_drop(connection, save, host_scope);
            if (!drop) return;
            auto record = row;
            record.append(std::to_string(drop->sequence)).push_back('\t');
            record.append(drop->body).push_back('\n');
            if (!silverfish::local_bridge::queue_input(std::move(record))) return;
            personal_use::consume_resident_inventory_drop(drop->sequence);
        }
    }

    bool publish_resident_drop_pickup(const world_loot::ResidentPickup& pickup, std::string row)
    {
        row.append(pickup.epoch).append("\t").append(pickup.id).append("\t")
            .append(std::to_string(pickup.sequence));
        if (pickup.heard) row.append(":heard");
        row.push_back('\n');
        return silverfish::local_bridge::queue_input(std::move(row));
    }

    void publish_resident_drop_nearby(const world_loot::ResidentSeat& seat, std::string_view prefix)
    {
        for (int count = 0; count < 4; ++count)
        {
            const auto pickup = world_loot::resident_nearby_pickup(seat);
            if (!pickup || !publish_resident_drop_pickup(*pickup, std::string{prefix}) ||
                !world_loot::consume_resident_nearby_pickup(seat, pickup->sequence)) return;
        }
    }

    void publish_resident_transport(const silverfish::session_observation::Snapshot& connection,
        RC::Unreal::UObject* save, std::string_view scope, std::string_view prefix)
    {
        if (!personal_use::configure_resident_transport(connection, save, scope)) return;
        if (const auto opened = personal_use::peek_resident_sealed_use())
        {
            std::string row{"native-resident-sealed-package-host\t"};
            row.append(prefix).append(std::to_string(opened->sequence)).append("\t").append(opened->body).push_back('\n');
            if (silverfish::local_bridge::queue_input(std::move(row)))
                personal_use::consume_resident_sealed_use(opened->sequence);
        }
        const auto intent = personal_use::peek_resident_transport();
        if (!intent) return;
        std::string row{"native-resident-transport-input\t"};
        row.append(prefix).append(std::to_string(intent->sequence)).append("\t").append(intent->kind).append("\t")
            .append(intent->guid).append("\t").append(intent->entry);
        const auto& pawn = connection.pawns.front();
        for (const auto value : {pawn.x, pawn.y, pawn.z})
        {
            row.push_back('\t');
            silverfish::local_bridge::append_status_number(row, value);
        }
        row.push_back('\n');
        if (silverfish::local_bridge::queue_input(std::move(row)))
            personal_use::consume_resident_transport(intent->sequence);
    }

    void append_destroyed_drop_bodies(const world_loot::ResidentSeat&, std::vector<world_loot::ResidentOwnedMotion>&);

    void publish_resident_drop_motion(const world_loot::ResidentSeat& seat, std::string_view prefix)
    {
        auto samples = world_loot::resident_owned_motion(seat);
        if (seat.host) append_destroyed_drop_bodies(seat, samples);
        const auto now = BridgeClock::now();
        std::erase_if(resident_drop_motion, [&](const auto& previous) {
            return std::ranges::find(samples, previous.first, &world_loot::ResidentOwnedMotion::id) == samples.end();
        });
        for (const auto& sample : samples)
        {
            const auto before = resident_drop_motion.find(sample.id);
            const auto previous_hold = before == resident_drop_motion.end() ? BridgeClock::time_point{} : before->second.held_report;
            const bool report_hold = sample.held && (before == resident_drop_motion.end() ||
                !before->second.sample.held || now - previous_hold >= std::chrono::milliseconds{500});
            const bool report_release = sample.awake && !sample.held && before != resident_drop_motion.end() &&
                before->second.sample.held;
            // Repeat a loss until the authoritative drop disappears from the frame.
            // The first notice can race a pending inventory claim or a transport retry.
            if (before != resident_drop_motion.end() && before->second.sample.gone == sample.gone)
            {
                if (sample.gone && now - before->second.sent < std::chrono::milliseconds{500}) continue;
                if (!sample.gone && !report_hold && sample.held == before->second.sample.held &&
                    sample.awake == before->second.sample.awake &&
                    std::ranges::equal(sample.transform, before->second.sample.transform, [](double a, double b) {
                        return std::abs(a - b) < .05;
                    })) continue;
            }
            std::string row{prefix};
            if (sample.gone)
            {
                row.append(sample.id).append("\tgone\n");
                if (!silverfish::local_bridge::queue_input(std::move(row))) return;
                resident_drop_motion.insert_or_assign(sample.id, PublishedDropMotion{sample, now, {}});
                continue;
            }
            // Hold and release edges also need a reliable report when the pose datagram is lost.
            const std::string_view mode = sample.held ? (report_hold ? "\t3" : "\t2")
                : report_release ? "\t4" : sample.awake ? "\t1" : "\t0";
            row.append(sample.id).append(mode);
            for (const auto value : sample.transform)
            {
                row.push_back('\t');
                silverfish::local_bridge::append_status_number(row, value);
            }
            row.push_back('\n');
            if (!silverfish::local_bridge::queue_input(std::move(row))) return;
            resident_drop_motion.insert_or_assign(sample.id, PublishedDropMotion{sample, now, report_hold ? now : previous_hold});
        }
    }

    namespace placed_pickup = silverfish::native_authored_pickup;

    bool publish_placed_pickup_press(RC::Unreal::UWorld* world, const door_input::ResidentPress& press,
                                     std::string row, bool ordinary_persistent = false)
    {
        if (!ordinary_persistent)
        {
            if (const auto critter = silverfish::resident_critter::focused(world, press.component))
            {
                append_status_field(row, critter->source);
                row.push_back('\t');
                append_status_field(row, critter->item);
                row.append("\t").append(std::to_string(press.sequence)).push_back('\n');
                return silverfish::local_bridge::queue_input(std::move(row));
            }
        }
        const auto source = placed_pickup::resident_source(world, press.component, ordinary_persistent);
        if (!source) return !ordinary_persistent;
        append_status_field(row, source->source);
        row.push_back('\t');
        append_status_field(row, source->class_path);
        row.append("\t").append(std::to_string(press.sequence));
        if (!press.nearby_pickup && silverfish::native_guest_item::stock_pickup_auto_equip(world, source->actor))
            row.append("\tauto");
        row.push_back('\n');
        if (!silverfish::local_bridge::queue_input(std::move(row))) return false;
        placed_pickup::preview_resident(world, source->source, source->class_path);
        return true;
    }

    void append_resident_loot_item(std::string& body, const escrow::RollRow& item)
    {
        body.append("native-loot-item");
        for (const auto& field : {item.actor_name, item.row.class_path, item.row.guid})
        {
            body.push_back('\t');
            append_status_field(body, field);
        }
        body.append("\t").append(std::to_string(item.ammo));
        for (const auto value : item.transform)
        {
            body.push_back('\t');
            silverfish::local_bridge::append_status_number(body, value);
        }
        body.push_back('\n');
    }

    std::string resident_roll_receipt(const loot::ResidentRoll& roll, std::span<const escrow::RollRow> rows)
    {
        std::string body{"loot-traits\t"};
        body.append(roll.trait == "none" ? "0\t" : "1\t").append(roll.trait)
            .append("\t").append(std::to_string(roll.trait_calls)).push_back('\n');
        for (const auto& item : rows)
        {
            append_resident_loot_item(body, item);
            body.append("loot-typed\t").append(item.row.guid).push_back('\t');
            append_status_field(body, item.row.text);
            body.push_back('\n');
        }
        for (std::size_t slot = 0; slot < roll.junk.size(); ++slot)
            if (!roll.junk[slot].empty())
                append_loot_columns(body, {"loot-junk", std::to_string(slot), roll.junk[slot]});
        return body;
    }

    void append_resident_crate_reply(std::string& output, std::string_view request, std::string_view area,
        std::string_view crate, std::string_view sequence, const ResidentCrateRoll* roll)
    {
        const auto state = roll ? std::string_view{"rolled"} : std::string_view{"unavailable"};
        const auto error = roll ? std::string_view{roll->error} : std::string_view{};
        append_loot_columns(output, {"native-loot-outcome-reply", "1", request, "connected", area,
            crate, sequence, error.empty() ? "accepted" : "error", error.empty() ? state : error});
        if (roll && error.empty())
        {
            output.append(roll->receipt);
            if (roll->lid_roll)
                append_loot_columns(output, {"native-loot-lid-target", std::format("{:.6f}", *roll->lid_roll)});
        }
    }

    bool publish_resident_crate_roll(ResidentCrateRoll& roll,
        const silverfish::native_guest_join::OrdinaryVisit& visit, std::string_view pawn)
    {
        if (roll.sent) return true;
        if (roll.needs_lid && roll.error.empty() && !roll.lid_roll)
        {
            const auto now = BridgeClock::now();
            const auto settled = loot::settled_resident_guest_vehicle_lid(
                RC::Unreal::Cast<RC::Unreal::UWorld>(roll.world.Get()), roll.vehicle.Get());
            if (!settled || !roll.lid_probe || std::abs(*settled - *roll.lid_probe) >= .002)
            {
                roll.lid_probe_started = now;
                roll.lid_probe = settled;
            }
            else if (now - roll.lid_probe_started >= std::chrono::milliseconds{150}) roll.lid_roll = settled;
            if (!roll.lid_roll)
            {
                if (roll.vehicle.Get() && now < roll.expiry - std::chrono::seconds{8}) return true;
                roll.error = "mutation_unverified_native_loot_vehicle_lid";
            }
        }
        auto row = resident_input_prefix("native-resident-crate-press", visit, pawn);
        const auto sequence = std::to_string(roll.sequence);
        row.append(sequence).push_back('\t');
        append_status_field(row, roll.crate);
        row.push_back('\n');
        const auto press_size = row.size();
        const auto payload_size = (roll.error.empty() ? roll.receipt : roll.error).size() + (roll.lid_roll ? 48 : 0);
        if (press_size > crate_outcome_input_limit || payload_size > crate_outcome_input_limit - press_size)
            return roll.sent = silverfish::local_bridge::queue_input(std::move(row));
        append_resident_crate_reply(row, sequence, visit.map, roll.crate, sequence, &roll);
        return roll.sent = silverfish::local_bridge::queue_input_record(std::move(row), press_size, &roll.delivered
#ifdef SILVERFISH_PRIVATE_CRATE_INPUT_TIMING
            , roll.sequence
#endif
            );
    }

    void cache_resident_roll(const door::Seat& seat, const silverfish::native_guest_join::OrdinaryVisit& visit,
        std::string_view pawn, const door_input::ResidentPress& press, const loot::ResidentRoll& roll)
    {
        ResidentCrateRoll stored{seat.world, seat.pawn, seat.save, std::string{visit.session}, std::string{visit.visit},
            roll.name, {}, roll.error, press.sequence, BridgeClock::now() + std::chrono::seconds{12}};
        if (roll.vehicle)
        {
            stored.needs_lid = true;
            stored.vehicle = roll.crate;
            stored.lid_roll = roll.lid_roll;
        }
        if (stored.error.empty())
        {
            loot::ContainerAddresses outputs{};
            std::ranges::transform(roll.items, outputs.begin(),
                [](const auto* actor) { return reinterpret_cast<std::uintptr_t>(actor); });
            std::vector<escrow::RollRow> rows;
            stored.error = escrow::export_stock_roll(roll.crate, outputs, roll.slots, rows);
            if (stored.error.empty()) stored.receipt = resident_roll_receipt(roll, rows);
        }
        if (roll.invoked && !stored.error.empty())
            stored.error.insert(0, "mutation_unverified_native_loot_local_roll: ");
        if (!loot::retire_resident_roll(seat.world, roll))
            stored.error = "mutation_unverified_native_loot_local_cleanup";
        publish_resident_crate_roll(resident_crate_rolls.emplace_back(std::move(stored)), visit, pawn);
    }

    bool try_publish_resident_crate(const door::Seat& seat, const silverfish::native_guest_join::OrdinaryVisit& visit,
        std::string_view pawn, const door_input::ResidentPress& press, bool early)
    {
        if (resident_crate_rolls.size() == 8)
        {
            const auto old = std::ranges::find(resident_crate_rolls, true, &ResidentCrateRoll::delivered);
            if (old == resident_crate_rolls.end()) return false;
            resident_crate_rolls.erase(old);
        }
        const auto roll = [&] {
            const IsolatedWorkTimer timer{engine_profile.max_crate_roll_us};
            loot::ResidentOpenPhases phases;
            const auto opened = loot::open_resident_crate(
                seat.world, press, seat.save, sampling_isolated_work() ? &phases : nullptr);
            if (opened && opened->error.empty() && phases.sequence &&
                (!engine_profile.crate_open.sequence || phases.stock_us > engine_profile.crate_open.stock_us))
            {
                engine_profile.crate_open = phases;
                engine_profile.crate_roll_dispatched_early = early;
            }
            return opened;
        }();
        if (!roll) return false;
        {
            const IsolatedWorkTimer timer{engine_profile.max_crate_receipt_us};
            cache_resident_roll(seat, visit, pawn, press, *roll);
        }
        const auto pending = door_input::peek_resident_interaction();
        if (pending && pending->sequence == press.sequence) door_input::consume_resident_interaction(press.sequence);
        return true;
    }

    void dispatch_early_resident_stock(RC::Unreal::UEngine* engine)
    {
        namespace guest = silverfish::native_guest_join;
        namespace items = silverfish::native_guest_item;
        namespace lockpick = silverfish::native_loot_crate_input;
        const bool nearby = world_loot::resident_nearby_pickup_pending();
        const auto press = door_input::peek_resident_interaction(resident_early_stock_checked);
        if (!nearby && !press) return;
        auto* world = RC::Unreal::Cast<RC::Unreal::UWorld>(resident_doors.world.Get());
        auto* save = resident_doors.save.Get();
        auto* local_pawn = resident_doors.pawn.Get();
        if (!world || !save || !silverfish::weather_reflection::live(local_pawn)) return;
        bool placed_pickup = false;
        bool crate = false;
        if (!nearby)
        {
            resident_early_stock_checked = press->sequence;
            if (!silverfish::weather_reflection::live(press->component) || press->desired_power || press->revive_player ||
                press->broker_station || !press->broker_offer.empty() || press->pawn != local_pawn) return;
            placed_pickup = press->placed_loose_pickup;
            crate = !placed_pickup && loot::is_known_resident_crate_press(world, press->component, true);
            if (!crate && !placed_pickup && !world_loot::owns_actor(press->component->GetOuterPrivate())) return;
        }
        if ((!crate && personal_use::resident_inventory_drop_pending()) ||
            world != silverfish::native_title_startup::command_world(engine) ||
            party_view::downed(world, static_cast<RC::Unreal::AActor*>(local_pawn)) ||
            !items::inventory_bootstrap_ready(save) || items::resident_throwable_pending() ||
            lockpick::peek_resident_lockpick(local_pawn) ||
            std::ranges::any_of(resident_crate_rolls, [](const ResidentCrateRoll& roll) { return !roll.sent; })) return;
        const auto observation = guest::observe_ordinary(world, std::nullopt);
        if (!observation || observation->phase != observation::Phase::connected || !observation->connection) return;
        const auto& connection = *observation->connection;
        const auto visit = guest::ordinary_visit(connection);
        if (!visit || visit->save != save || connection.world != world ||
            connection.driver != resident_doors.driver.Get()) return;
        const auto& pawn = connection.pawns.front();
        if (pawn.actor != local_pawn) return;
        const world_loot::ResidentSeat projection{world, local_pawn, save,
            visit->session, visit->visit, visit->map, visit->scope};
        if (nearby)
        {
            publish_resident_drop_nearby(projection,
                resident_input_prefix("native-resident-world-loot-press", *visit, pawn.name));
            return;
        }
        const door::Seat seat{world, connection.driver, connection.server_connection, connection.controller, pawn.actor, save};
        if (crate)
        {
            try_publish_resident_crate(seat, *visit, pawn.name, *press, true);
            return;
        }

        // The regular publication can retry the same head if the scoped FIFO cannot take the report.
        bool published = false;
        if (placed_pickup)
            published = publish_placed_pickup_press(world, *press,
                resident_input_prefix("native-resident-placed-pickup-guest", *visit, pawn.name), true);
        else
        {
            if (const auto pickup = world_loot::resident_pickup(projection, *press))
                published = publish_resident_drop_pickup(*pickup,
                    resident_input_prefix("native-resident-world-loot-press", *visit, pawn.name)
#ifdef SILVERFISH_PRIVATE_STOCK_PICKUP_TIMING
                    , press->sequence
#endif
                    );
        }
        if (!published) return;
#ifdef SILVERFISH_PRIVATE_STOCK_PICKUP_TIMING
        auto& timing = input_timing::pickup;
        if (timing.stock_sequence == press->sequence && timing.enqueued_us) timing.early = true;
#endif
        door_input::consume_resident_interaction(press->sequence);
    }

    void publish_resident_stock_presses(const door::Seat& seat,
        const silverfish::session_observation::Snapshot& connection,
        const silverfish::native_guest_join::OrdinaryVisit& visit, std::string& board_event, std::string& shop_event)
    {
        silverfish::resident_critter::observe(connection, observation::Seat::guest);
        if (!door_input::configure_resident_interaction(connection)) return;
        const auto pawn = std::string_view{connection.pawns.front().name};
        for (int count = 0; count < 4; ++count)
        {
            namespace items = silverfish::native_guest_item;
            const auto thrown = items::observe_resident_throwable(seat.pawn, seat.save);
            if (!thrown) break;
            auto row = resident_input_prefix("native-resident-throwable", visit, pawn);
            row.append(std::to_string(thrown->sequence)).append("\t").append(thrown->guid)
                .append("|").append(thrown->item_class).append("|").append(std::to_string(thrown->before))
                .append(thrown->toss ? "|1|" : "|0|").append(std::to_string(thrown->fuse_ms));
            if (const auto& pose = thrown->pose)
                row.append(std::format("|{:.3f},{:.3f},{:.3f}|{:.3f},{:.3f},{:.3f}", pose->location[0], pose->location[1],
                    pose->location[2], pose->rotation[0], pose->rotation[1], pose->rotation[2]));
            else row.append("|-|-");
            row.push_back('\n');
            if (!silverfish::local_bridge::queue_input(std::move(row))) break;
            items::consume_resident_throwable(thrown->sequence);
        }
        while (const auto outcome = silverfish::native_loot_crate_input::peek_resident_lockpick(seat.pawn))
        {
            auto row = resident_input_prefix("native-resident-lockpick-input", visit, pawn);
            append_loot_columns(row, {std::to_string(outcome->sequence), outcome->actor, outcome->guid,
                outcome->unlocked ? "1" : "0", std::to_string(outcome->before), std::to_string(outcome->spent),
                outcome->hinged ? "door" : "crate"});
            if (!silverfish::local_bridge::queue_input(std::move(row))) break;
            silverfish::native_loot_crate_input::consume_resident_lockpick(outcome->sequence);
        }
        const auto now = BridgeClock::now();
        std::erase_if(resident_crate_rolls, [&](const auto& roll) {
            return roll.expiry <= now || roll.world.Get() != seat.world || roll.pawn.Get() != seat.pawn ||
                roll.save.Get() != seat.save || roll.session != visit.session || roll.visit != visit.visit;
        });
        for (auto& roll : resident_crate_rolls)
            if (!publish_resident_crate_roll(roll, visit, pawn)) return;
        const bool inventory_ready = silverfish::native_guest_item::inventory_bootstrap_ready(seat.save);
        const world_loot::ResidentSeat projection{seat.world, seat.pawn, seat.save,
            visit.session, visit.visit, visit.map, visit.scope};
        if (inventory_ready)
        {
            personal_use::configure_resident_transport(connection, seat.save);
            publish_resident_inventory_drop(connection, seat.save, {},
                resident_input_prefix("native-resident-inventory-drop-guest", visit, pawn));
            publish_resident_drop_nearby(projection, resident_input_prefix("native-resident-world-loot-press", visit, pawn));
            publish_resident_drop_motion(projection, resident_input_prefix("native-resident-drop-motion-guest", visit, pawn));
        }
        for (int count = 0; count < 8; ++count)
        {
            const auto press = door_input::peek_resident_interaction();
            if (!press || press->pawn != seat.pawn) return;
            if (!press->broker_offer.empty())
            {
                auto* speaker = silverfish::native_broker_input::resident_offer_speaker(seat.world);
                if (speaker && speaker == press->component)
                {
                    auto row = resident_input_prefix("native-resident-broker-offer-input", visit, pawn);
                    row.append(std::to_string(press->sequence)).push_back('\t');
                    append_status_field(row, RC::to_utf8_string(speaker->GetFullName()));
                    row.append("\t").append(press->broker_offer).push_back('\n');
                    if (!silverfish::local_bridge::queue_input(std::move(row))) return;
                }
                if (!door_input::consume_resident_interaction(press->sequence)) return;
                continue;
            }
            if (press->placed_loose_pickup)
            {
                auto prefix = resident_input_prefix("native-resident-placed-pickup-guest", visit, pawn);
                if (!inventory_ready || !publish_placed_pickup_press(seat.world, *press, std::move(prefix)) ||
                    !door_input::consume_resident_interaction(press->sequence)) return;
                continue;
            }
            if (inventory_ready)
                if (const auto profile = silverfish::mosby_station_input::resident_profile(seat.world, seat.pawn, press->component);
                    !profile.empty())
                {
                    auto row = resident_input_prefix("native-resident-tape-input", visit, pawn);
                    row.append(std::to_string(press->sequence)).append("\t").append(profile).push_back('\n');
                    if (!silverfish::local_bridge::queue_input(std::move(row)) ||
                        !door_input::consume_resident_interaction(press->sequence)) return;
                    continue;
                }
            if (inventory_ready)
            {
                if (const auto pickup = world_loot::resident_pickup(projection, *press))
                {
                    if (!publish_resident_drop_pickup(*pickup, resident_input_prefix(
                            "native-resident-world-loot-press", visit, pawn)) ||
                        !door_input::consume_resident_interaction(press->sequence)) return;
                    continue;
                }
                if (try_publish_resident_crate(seat, visit, pawn, *press, false)) continue;
            }
            if (press->broker_station)
            {
                if (auto* station = silverfish::native_broker_input::resident_station(seat.world, press->component))
                {
                    auto row = resident_input_prefix("native-resident-broker-guest", visit, pawn);
                    row.append(std::to_string(press->sequence)).push_back('\t');
                    append_status_field(row, RC::to_utf8_string(station->GetFullName()));
                    row.push_back('\n');
                    if (!silverfish::local_bridge::queue_input(std::move(row))) return;
                }
            }
            else if (auto* board = door_input::resident_stock_board_target(*press))
            {
                auto event = board_view::begin(seat.world, seat.pawn, board, visit.visit, press->sequence);
                if (!event.empty()) board_event = std::move(event);
            }
            else if (auto* shop = resident_shop_enabled() ? shop_view::resident_target(seat.world, press->component) : nullptr)
            {
                auto event = shop_view::begin(seat.world, seat.pawn, shop, visit.visit);
                if (!event.empty()) shop_event = std::move(event);
            }
            else if (inventory_ready && resident_party_enabled() && press->revive_player)
            {
                std::string row{"native-resident-party-revive-input\t"};
                row.append(visit.map).append("\t").append(visit.scope).append("\t").append(visit.visit).append("\t")
                    .append(std::to_string(press->sequence)).append("\t").append(pawn).append("\t")
                    .append(std::to_string(*press->revive_player)).append("\t")
                    .append(std::to_string(press->revive_injury)).push_back('\n');
                if (!silverfish::local_bridge::queue_input(std::move(row))) return;
            }
            else if (auto intent = door_input::captured_resident_door(press->sequence))
            {
                auto row = resident_input_prefix("native-stock-door-press", visit, pawn);
                row.append(std::to_string(press->sequence)).append("\tstock-door:");
                append_status_field(row, intent->actor);
                row.push_back('|');
                if (intent->actor.starts_with("stream:")) row.append("stock-");
                row.append(intent->open ? "open\n" : "closed\n");
                if (!silverfish::local_bridge::queue_input(std::move(row))) return;
                door::preview_guest(seat, press->component, *intent, press->sequence);
            }
            else if (const auto outcome = power::from_press(seat, *press))
            {
                if (auto* cache = track_resident_power(outcome->actor, outcome->streamed_occurrence))
                {
                    auto row = resident_input_prefix("native-resident-stock-switch-press", visit, pawn);
                    row.append(std::to_string(press->sequence)).append(outcome->linked_door
                        ? "\tstock-linked-switch-state:" : "\tstock-switch-state:");
                    row.append(std::to_string(press->sequence)).append(outcome->state.powered ? ":1:" : ":0:");
                    append_status_field(row, outcome->actor);
                    row.push_back('\n');
                    if (!silverfish::local_bridge::queue_input(std::move(row))) return;
                    if (outcome->locally_applied) cache->state = outcome->state;
                    cache->pending = press->sequence;
                    cache->expires = now + std::chrono::seconds{4};
                    for (const auto& light : outcome->lights)
                        if (auto* linked = track_resident_power(light.actor, light.streamed_occurrence))
                        {
                            linked->state = light.state;
                            linked->pending = press->sequence;
                            linked->expires = now + std::chrono::seconds{4};
                        }
                }
            }
            if (!door_input::consume_resident_interaction(press->sequence)) return;
        }
    }

    std::string resident_melee_body(const melee::ResidentContact& event)
    {
        const auto& hit = event.contact;
        if (!hit.bone || !melee::valid_contact_bone(*hit.bone)) return {};
        std::string row = event.guid + '|' + hit.identity + ';' + hit.component;
        const auto append = [&](double value) {
            std::array<char, 32> bytes{};
            const auto result = std::to_chars(bytes.data(), bytes.data() + bytes.size(), value);
            if (result.ec != std::errc{}) return false;
            row.push_back(';');
            row.append(bytes.data(), result.ptr);
            return true;
        };
        if (!std::ranges::all_of(hit.offset, append) || !std::ranges::all_of(hit.direction, append) ||
            !append(hit.knockback)) return {};
        row.append(hit.breach ? ";1" : ";0");
        if (!std::ranges::all_of(hit.damage, append)) return {};
        row.push_back(';');
        row.append(hit.bone->empty() ? "-" : *hit.bone);
        if (row.size() > resident_melee_body_limit) return {};
        return row;
    }

    void append_resident_guest_prop(std::string& frame, const observation::Snapshot& connection)
    {
        namespace input = silverfish::native_interaction_input;
        guest_prop::install_hooks(input::release_resident_prop_movement);
        if (!guest_prop::available()) return;
        guest_prop::observe_ordinary(connection);
        frame.append("native-prop-carry-filter-ready\t").append(connection.map).push_back('\n');
        frame.append(guest_prop::rows(connection.world));
        for (int index = 0; index < 8; ++index)
        {
            auto edge = guest_prop::peek_edge(connection.world);
            if (edge.empty() || !silverfish::local_bridge::queue_input(std::move(edge))) break;
            guest_prop::consume_edge(connection.world);
        }
        auto pose = guest_prop::take_pose(connection.world);
        if (!pose.empty() && pose.size() <= local_prop_pose_limit)
        {
            std::unique_lock lock(mutex, std::try_to_lock);
            if (lock && attached) local_prop_pose = std::move(pose);
        }
    }

    struct ResidentMindcoreGuestLease
    {
        RC::Unreal::FWeakObjectPtr pawn;
        std::string visit;
        BridgeClock::time_point expires;
    };
    ResidentMindcoreGuestLease resident_mindcore_guest_lease;

    struct ResidentTapeNotice
    {
        RC::Unreal::FWeakObjectPtr world, widget;
        std::string visit;
        BridgeClock::time_point expires;
    };
    ResidentTapeNotice resident_tape_notice;
    silverfish::resident_cash_popup::Queue resident_cash_popups;

    void clear_resident_tape_notice()
    {
        if (auto* widget = resident_tape_notice.widget.Get())
            silverfish::native_title_surface::remove_stock_notice(widget);
        resident_tape_notice = {};
    }

    void append_resident_scientist_progress(std::string& frame, std::string_view area, RC::Unreal::UObject* save)
    {
        if (area == journal::scientist_map)
            if (const auto progress = journal::scientist_progress(save))
                frame.append(std::format("native-resident-scientist-progress\t{}\t{}\t{}\n",
                    progress->topics, progress->readings, progress->drill));
    }

    void append_resident_mindcore_guest(std::string& frame, const door::Seat& seat,
        const silverfish::native_guest_join::OrdinaryVisit& visit, std::string_view pawn)
    {
        namespace mindcore = silverfish::native_mindcore;
        namespace carry = silverfish::native_mindcore_carry;
        if (visit.map != mindcore::map)
        {
            resident_mindcore_guest_lease = {};
            carry::clear_resident_guest();
            return;
        }
        const bool held = resident_mindcore_guest_lease.pawn.Get() == seat.pawn &&
            resident_mindcore_guest_lease.visit == visit.visit && BridgeClock::now() < resident_mindcore_guest_lease.expires;
        if (!carry::observe_resident_guest(seat, held)) return;
        const auto scope = std::format("{}\t{}\t{}\t{}\t{}", visit.map, pawn, carry::actor_name, visit.session, visit.visit);
        frame.append("native-mindcore-guest-carry\t").append(scope).append(held ? "\theld\n" : "\tready\n");
        if (const auto edge = carry::peek_resident_input(seat.world))
        {
            auto row = resident_input_prefix("native-resident-mindcore-carry-toggle", visit, pawn);
            row.append(std::format("{}\t{}|{}|{:.3f}|{:.3f}\n", edge->sequence, edge->grab ? "grab" : "release",
                edge->pickup ? "pickup" : "interact", edge->pitch, edge->yaw));
            if (silverfish::local_bridge::queue_input(std::move(row)))
                carry::consume_resident_input(seat.world, edge->sequence);
        }
        static std::uint64_t aim_sequence{};
        if (held)
            if (const auto aim = carry::resident_aim(seat.world))
                frame.append(std::format("native-mindcore-carry-aim\t{}\t{}\t{:.3f}\t{:.3f}\t{:.3f}\t{:.3f}\t{:.3f}\n",
                    scope, ++aim_sequence, aim->pitch, aim->yaw, aim->grip[0], aim->grip[1], aim->grip[2]));
    }

    void append_resident_host_prop(std::string& frame, RC::Unreal::UWorld* world);
    std::string append_resident_host_party(std::string& frame, silverfish::native_host_resume::OrdinaryObservation& host);
    void publish_resident_host_presses(const silverfish::native_host_resume::OrdinaryObservation& host,
                                      std::string_view party_visit);
    void clear_resident_party();
    void clear_resident_wipe();
    void append_wipe_arrival(std::string&, const silverfish::native_host_resume::OrdinaryObservation&);

    bool tick_native_resident_guest(RC::Unreal::UEngine* engine,
                                    std::shared_ptr<const std::string>* reply_frame = nullptr)
    {
        namespace guest = silverfish::native_guest_join;
        namespace save = silverfish::native_save_scope;
        namespace startup = silverfish::native_title_startup;
        namespace title = silverfish::native_title_entry;
        namespace session = silverfish::session_observation;
        namespace pause = silverfish::native_session_exit_input;
        if ((!native_selectable_requested() && native_resident_requested() != ResidentOwner::guest) ||
            !native_dispatch_installed.load(std::memory_order_acquire))
            return false;

        const auto now = BridgeClock::now();
        bool retiring{};
        {
            std::scoped_lock lock(mutex, status_mutex);
            retiring = native_resident_retiring;
            if (!produces_resident_status(ResidentOwner::guest) || !runtime_initialized ||
                (!retiring && (coop_lua_registered || !resident_status_enabled ||
                native_title_attached || native_title_retiring.load(std::memory_order_relaxed)))) return false;
        }
        if (retiring)
        {
            silverfish::native_zone::clear_resident_guest();
            pause::clear_guest();
            reputation::clear_guest();
            if (resident_party_enabled()) clear_resident_party();
            if (guest_prop::available()) guest_prop::uninstall_hooks();
            melee::retire_ordinary_contacts();
            silverfish::campaign_npc::clear_resident_identities();
            clear_resident_stock_interactions();
            silverfish::native_guest_world_view::clear();
            silverfish::native_guest_lightning::clear_ordinary(nullptr);
            board_view::clear();
            journal::clear();
        }
        if (now < native_resident_next_sample)
        {
            if (!retiring && !reply_frame)
            {
                interpolate_resident_avatar(engine);
                dispatch_early_resident_stock(engine);
            }
            return true;
        }
        native_resident_next_sample = now + resident_status_period;
        const auto current = startup::command_context(engine);
        auto* world = current ? current->world : startup::command_world(engine);
        if (retiring)
        {
            if (guest::observation_due()) guest::poll(world, current);
            auto scope = save::selected_id();
            if (guest::ordinary_active())
            {
                // A vanished worker cannot restore its private save outside the stock title.
                const auto seat = current ? current : startup::command_seat(engine);
                const auto returned = guest::return_ordinary(world, seat, scope);
                if (!returned.accepted || !current || !guest::finish_ordinary(*current, scope).accepted) return true;
            }
            if (!scope.empty())
            {
                if (!current) return true;
                save::release_at_title(current->world, current->controller, scope);
                if (save::active()) return true;
            }
            if (!retire_resident_role(ResidentOwner::guest, current) || native_selectable_requested()) return true;
        }

        const auto observation = guest::observe_ordinary(world, current,
            retiring ? guest::OrdinaryPoll::status_only : guest::OrdinaryPoll::when_due);
        const auto sequence = ++native_resident_sequence;
        const auto rows = current ? title::rows(*current, sequence) : std::nullopt;
        const bool ready = rows && rows->startup && (!observation || observation->phase == session::Phase::ready);
        const auto scope = save::selected_id();
        std::string frame = "schema\t1\nseq\t" + std::to_string(sequence) + '\n';
        frame.append(native_resident_ack);
        frame.append("session\t");
        frame.append(observation && observation->role == session::Role::client ? "client\t" : "idle\t");
        if (ready) frame.append("ready\t");
        else if (observation)
        {
            switch (observation->phase)
            {
                case session::Phase::joining: frame.append("joining\t"); break;
                case session::Phase::connected: frame.append("connected\t"); break;
                case session::Phase::disconnected: frame.append("disconnected\t"); break;
                case session::Phase::leaving: frame.append("leaving\t"); break;
                default: frame.append("opening\t"); break;
            }
        }
        else frame.append("opening\t");
        frame.append(observation ? observation->map : session::world_package(world));
        frame.push_back('\t');
        frame.append(std::to_string(observation ? observation->clients : 0));
        frame.append(observation && observation->server ? "\t1\n" : "\t0\n");
        frame.append("native-save-scope\t").append(scope.empty() ? "-" : scope).push_back('\n');
        frame.append("native-resident-guest-status\t1\nnative-zone-loading-support\t1\n");
        if (observation && !observation->pending_pawn.empty())
        {
            frame.append("native-guest-binding-pending\t");
            append_status_field(frame, observation->pending_pawn);
            frame.push_back('\n');
        }
        guest::refresh_travel_cover(world, current ? current->controller : nullptr);
        frame.append(guest::travel_cover_rows(world));
        if (observation && observation->phase == session::Phase::connected)
        {
            frame.append("native-world-view-apply-local\t1\n");
            frame.append(silverfish::native_guest_world_view::rows(world));
            frame.append(silverfish::native_guest_lightning::rows_ordinary(world));
            frame.append(silverfish::native_guest_storm_ambience::rows(world));
        }
        else
        {
            silverfish::native_guest_world_view::clear();
            silverfish::native_guest_lightning::clear_ordinary(world);
            board_view::clear();
            journal::clear();
        }
        if (ready) frame.append(rows->title).append("\n").append(*rows->startup).push_back('\n');
        if (observation && !observation->diagnostic.empty())
        {
            frame.append("diagnostic\t");
            append_status_field(frame, observation->diagnostic);
            frame.push_back('\n');
        }
        std::optional<pause::PauseOffer> pause_offer;
        bool stock_visit = false;
        if (observation && observation->connection)
        {
            const auto& connection = *observation->connection;
            append_native_pawn_rows(frame, connection);
            if (const auto visit = guest::ordinary_visit(connection))
            {
                namespace items = silverfish::native_guest_item;
                const auto& pawn = connection.pawns.front();
                const auto seat = resident_door_seat(connection, visit->save);
                stock_visit = observation->phase == session::Phase::connected;
                if (stock_visit)
                {
                    loot::append_resident_runtime_crates(frame, connection, session::Seat::guest, visit->visit);
                    resident_cash_popups.advance(connection.world, pawn.actor, visit->visit);
                    if (resident_tape_notice.world.Get() &&
                        (resident_tape_notice.world.Get() != connection.world || resident_tape_notice.visit != visit->visit ||
                         BridgeClock::now() >= resident_tape_notice.expires)) clear_resident_tape_notice();
                    journal::observe_guest_photo(connection);
                    silverfish::native_player_callouts::observe_guest(connection, visit->save, visit->visit);
                    silverfish::native_player_callouts::append_status(frame);
                    append_resident_avatar(frame, appearance::capture_guest(connection, *visit), observation::Seat::guest);
                    publish_resident_avatar_motion(connection, visit->scope);
                    advance_resident_avatar(connection, visit->scope, visit->visit, frame);
                    publish_resident_terminal_power(seat, *visit, pawn.name);
                    silverfish::native_guest_primary_input::observe_weapon_cues(pawn.actor, visit->map);
                    append_resident_footsteps(frame, connection, visit->visit);
                    if (const auto sprint = silverfish::native_guest_movement::sprinting(pawn.actor))
                        frame.append("player-local-sprint\t").append(*sprint ? "1\n" : "0\n");
                    silverfish::campaign_npc::observe_resident_identities(connection, session::Seat::guest, visit->visit);
                    silverfish::native_stock_rest::observe_ordinary(connection, session::Seat::guest, visit->scope);
                    append_resident_dream(frame, connection, visit->scope, false);
                    if (resident_shop_enabled()) append_resident_barter_menu(frame, connection);
                    if (const auto status = resident_wallet_state.observe_guest(visit->save, visit->session, visit->scope))
                    {
                        frame.append("wallet\t").append(std::to_string(status->cash)).push_back('\n');
                        if (const auto& change = status->pending)
                            frame.append("wallet-guest-change\t").append(change->session).append("\t")
                                .append(change->stream).append("\t").append(std::to_string(change->sequence))
                                .append("\t").append(std::to_string(change->total)).push_back('\n');
                    }
                }
                std::string board_event, shop_event;
                resident_ladder::observe_guest(connection, *visit);
                if (stock_visit && resident_party_enabled()) party_view::observe_markers(connection, {}, visit->visit);
                publish_resident_stock_presses(seat, connection, *visit, board_event, shop_event);
                if (stock_visit)
                    silverfish::native_resident_sewer::publish_input(connection, visit->session, visit->visit,
                        visit->scope, silverfish::local_bridge::queue_input);
                if (stock_visit)
                {
                    silverfish::native_anomaly_fields::maintain_ordinary_breakables(connection.world);
                    silverfish::native_anomaly_fields::maintain_ordinary_acid(connection.world);
                    silverfish::native_anomaly_fields::maintain_ordinary_fixed(connection.world);
                    silverfish::native_anomaly_fields::maintain_ordinary_traps(connection.world, false);
                    frame.append(silverfish::native_anomaly_fields::maintain_ordinary_mobile_effects(connection.world, pawn.actor));
                    append_resident_guest_prop(frame, connection);
                    silverfish::native_stock_prop_motion::observe_ordinary_guest(connection, visit->visit);
                    (void)placed_pickup::observe_resident_quest_placement(
                        connection.world, pawn.actor, visit->map, visit->visit, false);
                    (void)placed_pickup::observe_resident_authored_quests(connection.world, pawn.actor, visit->visit, false);
                    append_resident_mindcore_guest(frame, seat, *visit, pawn.name);
                    append_resident_scientist_progress(frame, visit->map, visit->save);
                    if (resident_party_enabled())
                    {
                        frame.append("native-resident-party-guest\t1\nnative-resident-wipe\t1\n");
                        const std::array admitted{pawn.actor};
                        party_view::maintain(connection.world, admitted);
                    }
                }
                append_resident_board_menu(frame, connection, visit->visit, std::move(board_event));
                if (resident_shop_enabled())
                    append_resident_shop_menu(frame, connection, visit->visit, std::move(shop_event));
                append_resident_doors(frame, seat, visit->map, sequence, now);
                append_resident_power(frame, seat, visit->map, sequence);
                silverfish::native_loot_crate_input::append_guest_unlock_generation(frame, connection.world, visit->map);
                if (const auto instance = silverfish::native_flood_jammer::observe_ordinary_guest_instance(connection.world))
                    frame.append("native-resident-jammer-instance\t").append(std::to_string(instance)).push_back('\n');
                if (observation->phase == session::Phase::connected)
                    pause_offer = pause::observe_guest(connection.world, connection.driver,
                        connection.server_connection, connection.controller, pawn.actor);
                struct InventorySelection
                {
                    RC::Unreal::FWeakObjectPtr pawn, save;
                    BridgeClock::time_point retry;
                    bool stats_complete{}, selection_complete{};
                };
                static InventorySelection inventory_selection;
                if (items::inventory_bootstrap_ready(visit->save))
                {
                    if (inventory_selection.pawn.Get() != pawn.actor || inventory_selection.save.Get() != visit->save)
                        inventory_selection = {pawn.actor, visit->save, now};
                    if ((!inventory_selection.stats_complete || !inventory_selection.selection_complete) &&
                        now >= inventory_selection.retry)
                    {
                        inventory_selection.retry = now + std::chrono::milliseconds{250};
                        if (!inventory_selection.stats_complete)
                        {
                            const auto result = items::refresh_inventory_bootstrap_stats(pawn.actor, visit->save);
                            inventory_selection.stats_complete = result != "guest_inventory_bootstrap_stats_not_ready";
                            if (inventory_selection.stats_complete && !result.empty())
                                frame.append("diagnostic\t").append(result).push_back('\n');
                        }
                        if (!inventory_selection.selection_complete)
                        {
                            const auto result = items::restore_inventory_selection(pawn.actor, visit->save);
                            inventory_selection.selection_complete = result != "guest_inventory_selection_not_ready";
                            if (inventory_selection.selection_complete && !result.empty())
                                frame.append("diagnostic\t").append(result).push_back('\n');
                        }
                    }
                }
                if (items::inventory_bootstrap_ready(visit->save))
                    frame.append("native-resident-stock-inventory-drops\t1\n");
                const auto view = silverfish::native_inventory_view::observe_ordinary(connection);
                if (view)
                {
                    frame.append("native-inventory-view\tstock\t").append(std::to_string(sequence)).append("\t")
                        .append(visit->map).push_back('\t');
                    append_status_field(frame, pawn.name);
                    const auto count = std::to_string(view->backpack_cards);
                    frame.append("\t0\t").append(count).append("\t").append(count).push_back('\n');
                }
                auto layout = items::observe_inventory_layout(pawn.actor, visit->save, view.has_value());
                auto stash = items::observe_resident_stash(pawn.actor, visit->save,
                    silverfish::native_transport::resident_stash_stable);
                auto backpack = items::observe_resident_backpack(pawn.actor, visit->save,
                    silverfish::native_transport::resident_backpack_stable);
                struct LayoutReport
                {
                    std::optional<items::InventoryLayoutDelta>* delta;
                    void (*consume)(std::uint64_t);
                };
                const std::array layouts{LayoutReport{&layout, items::consume_inventory_layout},
                    LayoutReport{&stash, items::consume_resident_stash},
                    LayoutReport{&backpack, items::consume_resident_backpack}};
                // Reselect after each emission because backpack reports can have a second queued sequence.
                for (std::size_t index = 0; index < layouts.size(); ++index)
                {
                    const auto& report = *std::ranges::min_element(layouts, {}, [](const LayoutReport& report) {
                        return *report.delta ? (*report.delta)->sequence : std::numeric_limits<std::uint64_t>::max();
                    });
                    if (!*report.delta) break;
                    const auto& delta = **report.delta;
                    auto row = resident_input_prefix("native-resident-inventory-layout", *visit, pawn.name);
                    row.append(std::to_string(delta.sequence)).push_back('\t');
                    row.append(delta.body).push_back('\n');
                    if (!silverfish::local_bridge::queue_input(std::move(row))) break;
                    report.consume(delta.sequence);
                    if (report.delta == &backpack) backpack = items::peek_resident_backpack();
                    else report.delta->reset();
                }
                if (items::inventory_bootstrap_ready(visit->save))
                {
                    if (const auto opened = personal_use::peek_resident_sealed_use())
                    {
                        auto row = resident_input_prefix("native-resident-sealed-package", *visit, pawn.name);
                        row.append(std::to_string(opened->sequence)).append("\t").append(opened->body).push_back('\n');
                        if (silverfish::local_bridge::queue_input(std::move(row)))
                            personal_use::consume_resident_sealed_use(opened->sequence);
                    }
                    if (const auto used = personal_use::observe_resident_personal_use(
                            connection, visit->save, view ? view->screen : nullptr))
                    {
                        auto row = resident_input_prefix("native-resident-personal-consumable", *visit, pawn.name);
                        row.append(std::to_string(used->sequence)).push_back('\t');
                        row.append(used->body).push_back('\n');
                        if (silverfish::local_bridge::queue_input(std::move(row)))
                            personal_use::consume_resident_personal_use(used->sequence);
                    }
                    if (personal_use::resident_consumable_waiting()) frame.append("native-resident-consumable-waiting\t1\n");
                }
                else personal_use::retire_resident_personal_use();
                if (const auto* tick = silverfish::native_guest_sickness::pending_local_tick())
                {
                    auto row = resident_input_prefix(resident_passive_tick_action, *visit, pawn.name);
                    row.append(std::to_string(tick->sequence)).push_back('\t');
                    row.append(tick->body).push_back('\n');
                    if (silverfish::local_bridge::queue_input(std::move(row)))
                        silverfish::native_guest_sickness::consume_local_tick(tick->sequence);
                }
                if (const auto meal = cooked_meal::observe_resident_cooked_meal(connection, *visit))
                {
                    auto row = resident_input_prefix(resident_cooked_meal_action, *visit, pawn.name);
                    row.append(std::to_string(meal->sequence)).push_back('\t');
                    row.append(meal->body).push_back('\n');
                    if (silverfish::local_bridge::queue_input(std::move(row)))
                        cooked_meal::consume_resident_cooked_meal(meal->sequence);
                }
                if (items::inventory_bootstrap_ready(visit->save))
                {
                    silverfish::native_guest_reload_input::observe_local_result();
                    // Preserve captured reloads, shots and late contacts in the worker's ordered queue.
                    for (int index = 0; index < 8; ++index)
                    {
                        const auto shot = weapon_input::observe_resident_shot(connection, visit->save);
                        if (!shot) break;
                        const auto action = shot->kind == weapon_input::WeaponRecordKind::reload ? "native-resident-weapon-reload-result" :
                            shot->kind == weapon_input::WeaponRecordKind::contact ? "native-resident-weapon-contact" :
                            "native-resident-weapon-shot";
                        auto row = resident_input_prefix(action, *visit, pawn.name);
                        row.append(std::to_string(shot->sequence)).push_back('\t');
                        row.append(shot->body).push_back('\n');
                        if (!silverfish::local_bridge::queue_input(std::move(row))) break;
                        weapon_input::consume_resident_shot(shot->sequence);
                    }
                }
                else weapon_input::retire_resident_shots();
                if (const auto contact = melee::observe_ordinary_contact(connection))
                {
                    const auto body = resident_melee_body(*contact);
                    if (body.empty())
                        melee::consume_ordinary_contact(contact->sequence);
                    else
                    {
                        auto row = resident_input_prefix(resident_melee_action, *visit, pawn.name);
                        row.append(std::to_string(contact->sequence)).push_back('\t');
                        row.append(body).push_back('\n');
                        if (silverfish::local_bridge::queue_input(std::move(row)))
                            melee::consume_ordinary_contact(contact->sequence);
                    }
                }
                if (const auto dig = silverfish::native_host_dig::observe_resident_dig(connection, visit->save))
                {
                    const auto& ground = dig->contact;
                    const auto& at = ground.point;
                    const auto& normal = ground.normal;
                    auto row = resident_input_prefix("native-resident-dig-contact", *visit, pawn.name);
                    row.append(std::format("{}\t{}|contact:{:.4f},{:.4f},{:.4f},{:.6f},{:.6f},{:.6f}:{}\n",
                        dig->sequence, dig->guid, at[0], at[1], at[2], normal[0], normal[1], normal[2], ground.material));
                    if (silverfish::local_bridge::queue_input(std::move(row)))
                        silverfish::native_host_dig::consume_resident_dig(dig->sequence);
                }
                if (const auto selected = items::observe_local_equipment_selection(pawn.actor, visit->save))
                {
                    frame.append("native-guest-equipment-selection\t").append(observation->map).push_back('\t');
                    append_status_field(frame, pawn.name);
                    frame.append("\t").append(std::to_string(selected->sequence)).append("\t").append(selected->guid).push_back('\n');
                }
            }
            else
            {
                personal_use::retire_resident_personal_use();
                cooked_meal::retire_resident_cooked_meals();
                shop_view::clear_ordinary();
                weapon_input::retire_resident_shots();
                silverfish::native_host_dig::retire_resident_dig();
            }
            if (const auto intent = silverfish::native_guest_reload_input::observe_ordinary(connection))
            {
                frame.append("native-guest-reload-intent\t").append(observation->map).push_back('\t');
                append_status_field(frame, connection.pawns.front().name);
                frame.append("\t").append(std::to_string(intent->sequence)).append("\t").append(intent->guid);
                frame.append(intent->underbarrel ? "\tloki" : "\tprimary");
                if (!intent->ammo.empty()) frame.append("\t").append(intent->ammo);
                frame.push_back('\n');
            }
            static const bool health_fixture = environment_enabled(L"SILVERFISH_COOP_HEADLESS") &&
                environment_enabled(L"SILVERFISH_COOP_TITLE_FIXTURES");
            std::string_view health_diagnostic;
            if (const auto damage = silverfish::native_guest_health::observe_ordinary(
                    connection, health_fixture ? &health_diagnostic : nullptr))
            {
                silverfish::native_guest_health::append_resident_vitals(frame, connection.pawns.front());
                frame.append("native-client-damage\t").append(observation->map).push_back('\t');
                append_status_field(frame, connection.pawns.front().name);
                frame.append(damage->dead ? "\t1\t" : "\t0\t").append(std::to_string(damage->deal)).push_back('\t');
                frame.append(std::to_string(damage->direct)).push_back('\t');
                frame.append(std::to_string(damage->die)).push_back('\t');
                frame.append(std::to_string(damage->faults)).push_back('\n');
            }
            else if (!health_diagnostic.empty())
            {
                frame.append("diagnostic\tnative guest health: ").append(health_diagnostic).push_back('\n');
            }
        }
        if (pause_offer) append_pause_offer(frame, "guest", *pause_offer);
        else pause::clear_guest();
        // Gameplay input belongs to the active visit, which can outlive an individual Pause offer.
        if (!stock_visit && (!observation || observation->pending_pawn.empty()))
        {
            silverfish::native_zone::clear_resident_guest();
            loot::clear_resident_runtime_crates(session::Seat::guest);
            resident_cash_popups.clear();
            clear_resident_tape_notice();
            resident_mindcore_guest_lease = {};
            silverfish::native_mindcore_carry::clear_resident_guest();
            silverfish::native_player_callouts::retire();
            appearance::clear(observation::Seat::guest);
            clear_resident_avatar_projection();
            silverfish::native_guest_primary_input::observe_weapon_cues(nullptr, {});
            silverfish::campaign_npc::clear_resident_identities();
            silverfish::native_npc_barter_view::clear_ordinary();
            silverfish::native_stock_rest::observe_ordinary({}, session::Seat::guest, {});
            if (resident_party_enabled()) clear_resident_party();
            reputation::clear_guest();
            if (guest_prop::available()) guest_prop::uninstall_hooks();
            melee::retire_ordinary_contacts();
            clear_resident_stock_interactions();
        }
        if (observation && observation->world_start)
        {
            const auto& start = *observation->world_start;
            frame.append("native-guest-world-start\t").append(start.session).push_back('\t');
            frame.append(start.visit).push_back('\t');
            frame.append(start.map).push_back('\t');
            frame.append(std::to_string(start.seed)).push_back('\t');
            frame.append(std::to_string(start.milliseconds));
            if (start.static_seed)
                frame.append("\t").append(*start.static_seed ? std::to_string(**start.static_seed) : "-");
            frame.push_back('\n');
        }
        append_ordinary_clock_status(frame);
        auto snapshot = std::make_shared<const std::string>(std::move(frame));
        std::scoped_lock lock(mutex, status_mutex);
        if (!runtime_initialized || coop_lua_registered || native_resident_retiring || !resident_status_enabled)
            return true;
        if (!native_selectable_requested())
            native_resident_title_expiry = ready && scope.empty() ? now + resident_title_lifetime : BridgeClock::time_point{};
        if (reply_frame) *reply_frame = snapshot;
        status_frame.swap(snapshot);
        ++status_revision;
        return true;
    }

    void append_ordinary_host_scene(std::string& frame,
                                    const silverfish::native_host_resume::OrdinaryObservation* host,
                                    BridgeClock::time_point now)
    {
        struct SceneSample
        {
            RC::Unreal::FWeakObjectPtr world, driver, pawn, save;
            std::string scope, rows;
            BridgeClock::time_point refresh{};
        };
        static SceneSample sample;
        if (!host || !host->connection || host->connection->pawns.empty())
        {
            sample = {};
            return;
        }

        const auto& connection = *host->connection;
        const auto& local = connection.pawns.front();
        const bool same = sample.world.Get() == connection.world && sample.driver.Get() == connection.driver &&
            sample.pawn.Get() == local.actor && sample.save.Get() == local.save && sample.scope == host->scope;
        if (!same || now >= sample.refresh)
        {
            const auto rows = silverfish::native_world_scene::read_ordinary_host_rows(*host);
            sample = {connection.world, connection.driver, local.actor, local.save, std::string{host->scope},
                      rows.value_or(std::string{}), now + std::chrono::milliseconds{500}};
        }
        frame.append(sample.rows);
    }

    void sync_resident_replication_budget(std::string* frame, const observation::HostRoster* roster)
    {
        namespace U = RC::Unreal;
        namespace reflection = silverfish::weather_reflection;
        constexpr float player_hz = 20.f;
        struct Entry
        {
            U::FWeakObjectPtr pawn;
            float stock_frequency{};
        };
        static std::array<Entry, observation::host_roster_limit + 1> previous;
        static std::size_t previous_count{};
        if (!roster && !previous_count) return;
        const auto owned = std::span{previous}.first(previous_count);
        std::array<Entry, observation::host_roster_limit + 1> active;
        std::size_t count{};

        if (roster)
        {
            const auto limit = [&](U::AActor* pawn, std::string_view name) {
                if (!reflection::live(pawn) || pawn->GetWorld() != roster->world ||
                    reflection::flag(pawn, STR("bActorIsBeingDestroyed")) != false ||
                    reflection::flag(pawn, STR("bReplicates")) != true) return;
                auto* frequency = reflection::member<U::FFloatProperty>(pawn, STR("NetUpdateFrequency"));
                if (!frequency) return;
                const auto current = frequency->GetPropertyValueInContainer(pawn);
                if (!std::isfinite(current) || current <= 0.f) return;

                const auto prior = std::ranges::find_if(owned, [pawn](const auto& entry) {
                    return entry.pawn.Get() == pawn;
                });
                const auto stock = prior != owned.end() && current == player_hz ? prior->stock_frequency : current;
                if (current > player_hz) frequency->SetPropertyValueInContainer(pawn, player_hz);
                const auto effective = frequency->GetPropertyValueInContainer(pawn);
                if (effective == player_hz && stock > player_hz)
                    active[count++] = {pawn, stock};
                if (frame)
                    append_loot_columns(*frame, {"native-replication-rate", name,
                        std::to_string(stock), std::to_string(effective)});
            };
            limit(roster->pawn, roster->pawn_name);
            for (const auto& guest : roster->guests)
                if (guest.state == observation::RosterMemberState::ready)
                    limit(guest.pawn, guest.pawn_name);
        }

        const auto pinned = std::span{active}.first(count);
        for (const auto& entry : owned)
        {
            auto* pawn = entry.pawn.Get();
            if (!pawn || std::ranges::any_of(pinned, [pawn](const auto& current) {
                    return current.pawn.Get() == pawn;
                }) || reflection::flag(pawn, STR("bActorIsBeingDestroyed")) != false) continue;
            auto* frequency = reflection::member<U::FFloatProperty>(pawn, STR("NetUpdateFrequency"));
            if (frequency && frequency->GetPropertyValueInContainer(pawn) == player_hz)
                frequency->SetPropertyValueInContainer(pawn, entry.stock_frequency);
        }
        std::copy(pinned.begin(), pinned.end(), previous.begin());
        previous_count = count;
    }

    void append_ordinary_host_roster(std::string& frame, const observation::HostRoster& roster)
    {
        struct Peer
        {
            RC::Unreal::FWeakObjectPtr connection;
            std::uint64_t id{};
        };
        static RC::Unreal::FWeakObjectPtr world, driver;
        static std::uint64_t driver_id{}, next_peer{};
        static std::array<Peer, observation::host_roster_limit> peers;
        if (world.Get() != roster.world || driver.Get() != roster.driver)
        {
            world = roster.world;
            driver = roster.driver;
            peers = {};
            ++driver_id;
        }

        frame.append("native-roster-state\tqualified\td").append(std::to_string(driver_id)).push_back('\t');
        frame.append(std::to_string(roster.guests.size())).append("\t\n");
        std::array<Peer, observation::host_roster_limit> current{};
        std::size_t index{};
        for (const auto& guest : roster.guests)
        {
            const auto prior = std::ranges::find_if(peers, [&guest](const auto& entry) {
                return entry.connection.Get() == guest.connection;
            });
            const auto id = prior != peers.end() ? prior->id : ++next_peer;
            current[index++] = {guest.connection, id};
            frame.append(guest.state == observation::RosterMemberState::ready
                ? "native-roster\tready\tc" : "native-roster\tjoining\tc");
            frame.append(std::to_string(id)).push_back('\t');
            append_status_field(frame, guest.connection_name);
            frame.push_back('\t');
            append_status_field(frame, guest.controller_name.empty() ? "-" : guest.controller_name);
            frame.push_back('\t');
            append_status_field(frame, guest.pawn_name.empty() ? "-" : guest.pawn_name);
            frame.push_back('\n');
        }
        peers = current;
    }

    struct ResidentEquipmentReceipt
    {
        RC::Unreal::FWeakObjectPtr world, pawn, save, actor;
        std::string operation, guid, ammo_class;
        std::string_view kind, status;
        int rounds{};
        bool accepted{};
    };
    thread_local std::deque<ResidentEquipmentReceipt> resident_equipment;
    thread_local std::vector<ResidentEquipmentReceipt> resident_held;

    void remember_resident_held(const silverfish::session_observation::HostRoster& roster,
                                const ResidentEquipmentReceipt& selected)
    {
        namespace session = silverfish::session_observation;
        const auto held = std::ranges::find_if(resident_held, [&](const auto& old) {
            return old.world.Get() == roster.world && old.pawn.Get() == selected.pawn.Get();
        });
        if (held != resident_held.end())
        {
            *held = selected;
            return;
        }
        if (resident_held.size() >= session::host_roster_limit)
        {
            // Dormant rows can survive a brief census gap. A new ready pawn
            // can take one of those slots without displacing a live peer.
            const auto dormant = std::ranges::find_if(resident_held, [&](const auto& old) {
                return old.world.Get() != roster.world || std::ranges::none_of(roster.guests, [&](const auto& member) {
                    return member.state == session::RosterMemberState::ready && member.pawn == old.pawn.Get();
                });
            });
            if (dormant == resident_held.end()) return;
            resident_held.erase(dormant);
        }
        resident_held.push_back(selected);
    }

    struct ResidentReloadReceipt
    {
        RC::Unreal::FWeakObjectPtr world, pawn, save;
        std::string operation, guid, requested_round;
        bool underbarrel{};
        silverfish::native_guest_item::DetachedReload result;
    };
    thread_local std::deque<ResidentReloadReceipt> resident_reload_receipts;

    struct ResidentLayoutReceipt
    {
        RC::Unreal::FWeakObjectPtr world, pawn, save;
        std::string scope, operation, body;
        std::string_view outcome;
    };
    thread_local std::deque<ResidentLayoutReceipt> resident_layout_receipts;

    struct ResidentQuestXpReceipt
    {
        RC::Unreal::FWeakObjectPtr save;
        std::string operation;
        int amount{};
        silverfish::stock_board_contract::DetachedQuestXpResult result;
    };
    thread_local std::deque<ResidentQuestXpReceipt> resident_quest_xp_receipts;

    struct ResidentConsumableReceipt
    {
        RC::Unreal::FWeakObjectPtr world, pawn, save;
        std::string scope, operation, body, outcome;
        std::int64_t sequence{};
        NativeCommand action;
    };
    thread_local std::deque<ResidentConsumableReceipt> resident_consumable_receipts;

    struct ResidentContactReceipt
    {
        static constexpr std::string_view pending_room = "native_weapon_contact_room_pending";
        static constexpr auto room_timeout = std::chrono::milliseconds{500};

        struct RoomWait
        {
            std::size_t index;
            BridgeClock::time_point expires;
        };

        std::string operation, body, status, effect;
        std::int64_t sequence{};
        std::size_t settled_contacts{};
        std::optional<RoomWait> room_wait;
    };

    struct ResidentShotReceipt
    {
        RC::Unreal::FWeakObjectPtr projectile;
        std::string guid, operation, body;
        std::int64_t sequence{};
        NativeCommand action;
        std::string shot_status;
        int projectile_count{};
        std::uint32_t contact_ordinals{}, detonation_ordinals{};
        std::vector<ResidentContactReceipt> contacts;
        std::array<std::uint8_t, silverfish::native_guest_item::resident_projectile_limit> prop_ordinals{};
    };
    struct ResidentGuestShots
    {
        RC::Unreal::FWeakObjectPtr world, pawn, save;
        std::string visit;
        std::deque<ResidentShotReceipt> receipts;
    };
    thread_local std::list<ResidentGuestShots> resident_guest_shots;
    constexpr std::size_t resident_shots_per_guest = 192;

    struct ResidentMeleeReceipt
    {
        RC::Unreal::FWeakObjectPtr world, pawn, save;
        std::string visit, operation, body;
        std::int64_t sequence{};
        std::string_view status, effect;
        BridgeClock::time_point room_expires{};
    };
    thread_local std::deque<ResidentMeleeReceipt> resident_melee_receipts, resident_dig_receipts;

    struct ThrowableSettlement
    {
        RC::Unreal::FWeakObjectPtr world, pawn, save;
        std::string operation, sequence, request;
        silverfish::native_guest_item::DetachedThrowable reply;
    };

    thread_local std::deque<ThrowableSettlement> throwable_settlements;

    void clear_resident_combat_receipts()
    {
        resident_reload_receipts.clear();
        resident_guest_shots.clear();
        resident_melee_receipts.clear();
        resident_dig_receipts.clear();
        throwable_settlements.clear();
    }

    void append_resident_equipment(std::string& frame, const silverfish::session_observation::HostRoster& roster)
    {
        namespace session = silverfish::session_observation;
        namespace items = silverfish::native_guest_item;
        const auto retired = [&roster](const auto& receipt) {
            return receipt.world.Get() != roster.world || !receipt.pawn.Get() || !receipt.save.Get();
        };
        std::erase_if(resident_equipment, retired);
        std::erase_if(resident_reload_receipts, retired);
        std::erase_if(resident_layout_receipts, retired);
        std::erase_if(resident_quest_xp_receipts, [](const auto& receipt) { return !receipt.save.Get(); });
        std::erase_if(resident_consumable_receipts, retired);
        std::erase_if(resident_guest_shots, retired);
        std::erase_if(resident_held, [&](const auto& held) {
            return retired(held) || !items::still_equipped(held.pawn.Get(), held.save.Get(), held.actor.Get());
        });
        for (const auto& member : roster.guests)
        {
            if (member.state != session::RosterMemberState::ready) continue;
            const auto current = std::ranges::find_if(resident_held, [&](const auto& held) {
                return held.pawn.Get() == member.pawn;
            });
            if (current == resident_held.end() || current->kind.empty()) continue;
            frame.append("native-guest-equipped-weapon\t");
            append_status_field(frame, member.pawn_name);
            frame.append("\t").append(current->guid).append("\t").append(current->kind).append("\t")
                .append(std::to_string(current->rounds)).append("\t-\t");
            append_status_field(frame, current->ammo_class.empty() ? "-" : current->ammo_class);
            frame.push_back('\n');
        }
    }

    void discard_resident_escrows(RC::Unreal::UWorld* world = nullptr);

    void publish_resident_rest_selection(const silverfish::native_host_resume::OrdinaryObservation* host)
    {
        namespace rest = silverfish::native_stock_rest;
        static thread_local RC::Unreal::FWeakObjectPtr world;
        static thread_local std::string pending;
        if (!host || !host->connection)
        {
            rest::observe_ordinary({}, observation::Seat::host, {});
            world.Reset();
            pending.clear();
            return;
        }
        const auto& connection = *host->connection;
        if (world.Get() != connection.world)
        {
            world = connection.world;
            pending.clear();
        }
        rest::observe_ordinary(connection, observation::Seat::host, host->scope);
        if (pending.empty())
        {
            if (const auto selection = rest::take_ordinary_selection(*host))
                pending = std::format("native-resident-rest-selection\t{}\t{}\t{}\t{}\t{}\t{}",
                    selection->sequence, selection->map, selection->pawn, selection->actor,
                    selection->hours, selection->insomnia ? 1 : 0);
        }
        if (!pending.empty() && silverfish::local_bridge::queue_input(pending)) pending.clear();
    }

    bool tick_native_resident_host(RC::Unreal::UEngine* engine,
                                   std::shared_ptr<const std::string>* reply_frame = nullptr)
    {
        namespace host = silverfish::native_host_resume;
        namespace creator = silverfish::native_stock_creator;
        namespace save = silverfish::native_save_scope;
        namespace startup = silverfish::native_title_startup;
        namespace title = silverfish::native_title_entry;
        namespace session = silverfish::session_observation;
        namespace pause = silverfish::native_session_exit_input;
        namespace zone = silverfish::native_zone;
        if ((!native_selectable_requested() && native_resident_requested() != ResidentOwner::host) ||
            !native_dispatch_installed.load(std::memory_order_acquire))
        {
            sync_resident_replication_budget(nullptr, nullptr);
            pause::clear_host();
            zone::clear_resident_host();
            loot::clear_resident_runtime_crates(session::Seat::host);
            return false;
        }

        const auto now = BridgeClock::now();
        bool retiring{};
        bool unavailable{};
        {
            std::scoped_lock lock(mutex, status_mutex);
            retiring = native_resident_retiring;
            unavailable = !produces_resident_status(ResidentOwner::host) || !runtime_initialized ||
                (!retiring && (coop_lua_registered || !resident_status_enabled ||
                native_title_attached || native_title_retiring.load(std::memory_order_relaxed)));
        }
        if (unavailable)
        {
            sync_resident_replication_budget(nullptr, nullptr);
            pause::clear_host();
            zone::clear_resident_host();
            loot::clear_resident_runtime_crates(session::Seat::host);
            if (resident_party_enabled()) clear_resident_party();
            else death::retire_resident_host();
            resident_friendly_fire_scope.clear();
            silverfish::native_host_weather::retire_resident();
            discard_resident_escrows();
            resident_equipment.clear();
            resident_held.clear();
            clear_resident_combat_receipts();
            resident_layout_receipts.clear();
            resident_consumable_receipts.clear();
            silverfish::native_stock_prop_motion::clear_ordinary_host();
            loot::clear_resident_junk();
            host_prop::clear();
            resident_quest_xp_receipts.clear();
            silverfish::native_resident_barter::clear_host();
            return false;
        }
        if (retiring)
        {
            sync_resident_replication_budget(nullptr, nullptr);
            pause::clear_host();
            zone::clear_resident_host();
            death::retire_resident_host();
            resident_friendly_fire_scope.clear();
            silverfish::native_host_weather::retire_resident();
            silverfish::campaign_npc::clear_resident_identities();
            clear_resident_stock_interactions();
            discard_resident_escrows();
            resident_equipment.clear();
            resident_held.clear();
            clear_resident_combat_receipts();
            resident_layout_receipts.clear();
            resident_consumable_receipts.clear();
            silverfish::native_stock_prop_motion::clear_ordinary_host();
            loot::clear_resident_junk();
            host_prop::clear();
        }
        if (now < native_resident_next_sample)
        {
            if (!retiring && !reply_frame) interpolate_resident_avatar(engine);
            return true;
        }
        native_resident_next_sample = now + resident_status_period;

        const auto current = startup::command_context(engine);
        auto* world = current ? current->world : startup::command_world(engine);
        auto creation = creator::observe(world, current);
        std::string_view adoption_diagnostic;
        if (creation && creation->stage == creator::Stage::verified)
        {
            const auto adopted = host::adopt_creator_host(world, *creation);
            if (adopted.accepted) creation.reset();
            else adoption_diagnostic = adopted.message;
        }
        auto observation = host::observe_ordinary(world, current);
        const auto scope = save::selected_id();
        if (retiring || !observation || observation->phase != session::Phase::hosting ||
            !observation->connection || !observation->connection->clients)
            resident_host_reputation = {};
        const bool creator_at_title = current && creation &&
            (creation->stage == creator::Stage::cancelled || creation->stage == creator::Stage::failed);
        if (retiring)
        {
            if (resident_party_enabled()) clear_resident_party();
            if (creator::active())
            {
                if (!creator_at_title)
                {
                    creator::cancel(world, scope);
                    return true;
                }
                if (!creator::finish(*current, scope).accepted) return true;
            }
            if (host::ordinary_active())
            {
                if (!observation || observation->phase != session::Phase::ready || !current)
                {
                    host::return_ordinary(world, current, scope);
                    return true;
                }
                if (!silverfish::native_host_guest_save::close_scope(*current, scope).accepted ||
                    !host::finish_ordinary(*current, scope).accepted) return true;
                observation.reset();
            }
            else if (!scope.empty())
            {
                if (!current || !save::release_at_title(current->world, current->controller, scope).accepted) return true;
            }
            retire_resident_role(ResidentOwner::host, current);
            return true;
        }

        const auto sequence = ++native_resident_sequence;
        const auto rows = current ? title::rows(*current, sequence) : std::nullopt;
        const bool ready = rows && rows->startup && (!creation || creator_at_title) &&
            (!observation || observation->phase == session::Phase::ready);
        const bool hosting = observation && observation->phase == session::Phase::hosting && observation->connection;
        if (!hosting)
        {
            silverfish::campaign_npc::clear_resident_identities();
            silverfish::native_player_callouts::retire();
            appearance::clear(observation::Seat::host);
            clear_resident_avatar_projection();
            board_view::clear();
        }
        std::string frame = "schema\t1\nseq\t" + std::to_string(sequence) + '\n';
        frame.append(native_resident_ack);
        if (ready) frame.append("session\tidle\tready\t");
        else if (hosting) frame.append("session\thost\thosting\t");
        else if (observation && observation->phase == session::Phase::leaving) frame.append("session\thost\tleaving\t");
        else frame.append(observation || creation ? "session\thost\topening\t" : "session\tidle\topening\t");
        frame.append(observation ? observation->map : session::world_package(world)).push_back('\t');
        frame.append(std::to_string(hosting ? observation->connection->clients : 0)).append("\t0\n");
        frame.append("native-save-scope\t").append(scope.empty() ? "-" : scope).push_back('\n');
        frame.append("native-resident-host-status\t1\n");
        if (ready) frame.append(rows->title).append("\n").append(*rows->startup).push_back('\n');
        if (creation)
        {
            constexpr std::array stages{"opening", "creating", "travelling", "travelling",
                "opening", "failed", "cancelled", "failed"};
            frame.append("native-stock-creator\t").append(stages[static_cast<std::size_t>(creation->stage)]).push_back('\t');
            frame.append(creation->map.empty() ? "-" : creation->map).push_back('\t');
            frame.append(creation->slot).push_back('\n');
            const auto message = adoption_diagnostic.empty() ? creation->diagnostic : adoption_diagnostic;
            if (!message.empty())
            {
                frame.append("diagnostic\t");
                append_status_field(frame, message);
                frame.push_back('\n');
            }
        }
        if (observation && !observation->diagnostic.empty())
        {
            frame.append("diagnostic\t");
            append_status_field(frame, observation->diagnostic);
            frame.push_back('\n');
        }
        sync_resident_replication_budget(&frame, hosting && observation->roster &&
            !scope.empty() && scope == observation->scope ? &*observation->roster : nullptr);
        append_ordinary_host_scene(frame, hosting ? &*observation : nullptr, now);
        frame.append(silverfish::native_host_dig::observe_handoff(hosting && observation->roster &&
            !scope.empty() && scope == observation->scope ? &*observation : nullptr));
        publish_resident_rest_selection(hosting ? &*observation : nullptr);
        resident_ladder::maintain_host(hosting ? &*observation : nullptr);
        if (hosting && !scope.empty() && scope == observation->scope)
        {
            silverfish::native_stock_prop_motion::observe_ordinary_host(*observation->connection, scope);
            loot::publish_resident_junk(*observation->connection, scope);
            append_resident_host_prop(frame, world);
        }
        else
        {
            silverfish::native_stock_prop_motion::clear_ordinary_host();
            loot::clear_resident_junk();
            host_prop::clear();
        }
        std::optional<pause::PauseOffer> pause_offer;
        if (hosting && !scope.empty() && scope == observation->scope && observation->connection->world == world &&
            !observation->connection->server_connection && !observation->connection->pawns.empty())
        {
            const auto& connection = *observation->connection;
            const auto& local = connection.pawns.front();
            silverfish::native_guest_primary_input::observe_weapon_cues(local.actor, observation->map);
            pause_offer = pause::observe_host(connection.world, connection.driver, connection.controller, local.actor);
        }
        else
        {
            silverfish::native_guest_primary_input::observe_weapon_cues(nullptr, {});
            clear_resident_footsteps();
            pause::clear_host();
        }
        if (pause_offer) append_pause_offer(frame, "host", *pause_offer);
        if (hosting && observation->roster && !scope.empty() && scope == observation->scope)
        {
            if (zone::configure_resident_host(*observation->roster, scope))
            {
                frame.append("native-zone-party-guard\t1\n");
                zone::publish_resident_request();
                zone::append_runtime_walls(frame);
            }
        }
        else zone::clear_resident_host();
        if (!hosting || !observation->roster || scope.empty() || scope != observation->scope)
            silverfish::native_guest_health::retire_resident_host_vitals();
        if (!hosting)
        {
            loot::clear_resident_runtime_crates(session::Seat::host);
            silverfish::resident_mushrooms::clear();
            if (resident_party_enabled())
            {
                clear_resident_party();
                door_input::clear_resident_interaction();
            }
            else death::retire_resident_host();
        }
        if (hosting)
        {
            discard_resident_escrows(world);
            const auto& connection = *observation->connection;
            if (!scope.empty() && scope == observation->scope) append_resident_dream(frame, connection, scope, true);
            std::string party_visit;
            if (observation->roster && !scope.empty() && scope == observation->scope)
                party_visit = append_resident_host_party(frame, *observation);
            else if (resident_party_enabled()) clear_resident_party();
            else death::retire_resident_host();
            append_native_pawn_rows(frame, connection);
            if (observation->roster && !scope.empty() && scope == observation->scope)
                silverfish::resident_mushrooms::append_host(frame, connection);
            else silverfish::resident_mushrooms::clear();
            if (const auto visit = journal::observe_host_photo(connection))
                frame.append("native-stock-photo-visit\t").append(std::to_string(visit)).push_back('\n');
            if (!scope.empty() && scope == observation->scope)
            {
                append_resident_avatar(frame, appearance::capture_host(*observation, scope), observation::Seat::host);
                if (connection.clients) publish_resident_avatar_motion(connection, scope);
                advance_resident_avatar(connection, scope, {}, frame);
            }
            else clear_resident_avatar_projection();
            silverfish::native_host_weather::append_resident(frame, connection);
            if (!connection.pawns.empty())
            {
                auto* save = connection.pawns.front().save;
                const auto seat = resident_door_seat(connection, save);
                if (connection.clients && observation->roster && !scope.empty() && scope == observation->scope)
                    append_resident_footsteps(frame, connection, scope);
                else clear_resident_footsteps();
                if (observation->roster && !scope.empty() && scope == observation->scope)
                {
                    loot::append_resident_runtime_crates(frame, connection, session::Seat::host, scope);
                    loot::append_resident_host_vehicle_lid(frame, connection.world);
                    frame.append("native-resident-placed-respawn-revision\t").append(
                        std::to_string(placed_pickup::resident_stock_respawn_revision(connection.world))).push_back('\n');
                    namespace mindcore = silverfish::native_mindcore;
                    namespace carry = silverfish::native_mindcore_carry;
                    append_resident_scientist_progress(frame, observation->map, save);
                    frame.append(placed_pickup::observe_resident_quest_placement(
                        connection.world, connection.pawns.front().actor, observation->map, scope, true));
                    frame.append(placed_pickup::observe_resident_authored_quests(
                        connection.world, connection.pawns.front().actor, scope, true));
                    frame.append(silverfish::native_lenny_quest::observe_resident_host(
                        *observation->roster, save, scope));
                    if (observation->map == mindcore::map)
                        if (const auto scene = mindcore::observe_resident_host(seat))
                        {
                            frame.append(mindcore::scene_row(*scene));
                            frame.append("native-mindcore-carry-capability\t").append(mindcore::map).push_back('\t');
                            frame.append(carry::actor_name).push_back('\n');
                            frame.append(carry::resident_authority_row(seat));
                        }
                    frame.append("native-resident-stock-inventory-drops\t1\n");
                    publish_resident_host_presses(*observation, party_visit);
                    silverfish::native_loot_crate_input::append_host_crate_unlocks(frame, world, observation->map);
                    if (silverfish::stock_enemy_drops::pending_farmhouse_birth(connection.world))
                        frame.append("native-buried-birth-pending\t1\n");
                    if (connection.clients && silverfish::campaign_escape::state(connection.controller) ==
                        silverfish::campaign_escape::Menu::escaped)
                        frame.append("campaign-escaped\t1\n");
                    if (const auto balances = wallets::Wallet::read_balances(save))
                    {
                        frame.append("wallet\t").append(std::to_string(balances->cash)).push_back('\n');
                        frame.append("campaign-debt\t").append(std::to_string(balances->debt)).push_back('\n');
                    }
                    if (connection.clients)
                    {
                        if (observation->roster) append_resident_host_reputation(frame, *observation->roster, save, scope, now);
                        silverfish::campaign_npc::observe_resident_identities(connection, session::Seat::host, scope);
                    }
                    else silverfish::campaign_npc::clear_resident_identities();
                }
                append_resident_board_menu(frame, connection, scope);
                if (resident_shop_enabled()) frame.append(silverfish::finite_shop::stock_revision_rows(connection));
                frame.append("native-inventory-take-ammo-capability\t1\n");
                append_resident_doors(frame, seat, observation->map, sequence, now);
                append_resident_power(frame, seat, observation->map, sequence);
                silverfish::native_anomaly_fields::maintain_ordinary_traps(connection.world, true);
                silverfish::native_anomaly_fields::observe_ordinary_observer_host(connection);
                silverfish::native_flood_jammer::append_ordinary_objective(frame, connection);
                if (const auto jammer = silverfish::native_flood_jammer::observe_ordinary_projection(connection.world); !jammer.empty())
                    frame.append("native-resident-jammer-state\t").append(jammer).push_back('\n');
                if (connection.clients)
                {
                    if (const auto roster = silverfish::native_anomaly_fields::ordinary_breakable_roster(connection.world))
                    {
                        frame.append("native-destructible-roster\t").append(observation->map).append("\t").append(roster->intact);
                        if (!roster->retired_streamed.empty()) frame.append("\t").append(roster->retired_streamed);
                        frame.push_back('\n');
                    }
                    if (const auto roster = silverfish::native_anomaly_fields::ordinary_acid_roster(connection.world))
                        frame.append("native-acid-pool-roster\t").append(observation->map).append("\t").append(*roster).push_back('\n');
                    frame.append(silverfish::native_anomaly_fields::ordinary_fixed_rows(connection.world));
                    frame.append(silverfish::native_anomaly_fields::ordinary_drum_fire_rows(connection.world));
                    frame.append(silverfish::native_anomaly_fields::ordinary_stock_explosion_rows(connection.world));
                    frame.append(silverfish::native_anomaly_fields::ordinary_angler_rows(connection.world));
                    if (const auto& roster = silverfish::native_anomaly_fields::ordinary_electrode_roster(connection.world); !roster.empty())
                        frame.append("native-resident-electrodes-roster\t").append(roster).push_back('\n');
                    if (const auto& roster = silverfish::native_anomaly_fields::ordinary_mobile_canisters(connection.world); !roster.empty())
                        frame.append("native-mobile-canisters-roster\t").append(roster).push_back('\n');
                }
            }
            if (observation->roster)
            {
                append_ordinary_host_roster(frame, *observation->roster);
                append_resident_equipment(frame, *observation->roster);
                if (const auto formation = zone::observe_resident_slate(*observation->roster, scope))
                    append_loot_columns(frame, {"native-dream-formation", observation->map,
                        std::to_string(formation->adjustments), std::to_string(formation->enrolled), formation->detail});
                frame.append("native-paired-save-capture\t1\n");
                frame.append(silverfish::native_host_guest_save::status_rows(
                    *observation->roster, connection.pawns.front().save, scope));
            }
            if (!observation->creator_working_slot.empty())
            {
                frame.append("native-stock-creator\tverified\t").append(observation->map).push_back('\t');
                frame.append(observation->creator_working_slot).push_back('\n');
            }
            if (const auto* arrival = observation->arrival)
            {
                frame.append("native-authored-arrival\t").append(observation->map).push_back('\t');
                append_status_field(frame, arrival->actor);
                frame.push_back('\t');
                append_status_field(frame, arrival->placement);
                for (const auto coordinate : arrival->position)
                {
                    frame.push_back('\t');
                    silverfish::local_bridge::append_status_number(frame, coordinate);
                }
                frame.push_back('\n');
            }
            if (resident_party_enabled()) append_wipe_arrival(frame, *observation);
            if (!observation->matrix_trip.empty())
                frame.append("native-resident-matrix-arrival\t").append(observation->matrix_trip).push_back('\n');
            const auto append_host_save = [&frame](std::string_view state, std::string_view generation,
                                                   std::string_view map, std::string_view pawn, const auto& saved) {
                frame.append("native-host-save\t").append(state).push_back('\t');
                frame.append(generation).push_back('\t');
                frame.append(map).push_back('\t');
                append_status_field(frame, pawn);
                for (const auto value : {saved.seed, saved.backpack_count, saved.equipment_count})
                    frame.append("\t").append(std::to_string(value));
                frame.push_back('\t');
                if (saved.eather_remainder) silverfish::local_bridge::append_status_number(frame, *saved.eather_remainder);
                else frame.push_back('-');
                frame.push_back('\n');
            };
            if (observation->captured)
            {
                const auto& captured = *observation->captured;
                append_host_save("captured", captured.slot, captured.map, captured.pawn, captured);
            }
            else if (observation->restored && !connection.pawns.empty() && connection.pawns.front().guest_slot == 0)
                append_host_save("restored", observation->generation, observation->map,
                                 connection.pawns.front().name, *observation->restored);
        }
        else silverfish::native_host_weather::retire_resident();
        auto snapshot = std::make_shared<const std::string>(std::move(frame));
        std::scoped_lock lock(mutex, status_mutex);
        if (!runtime_initialized || coop_lua_registered || native_resident_retiring || !resident_status_enabled)
            return true;
        if (!native_selectable_requested())
            native_resident_title_expiry = ready && scope.empty() ? now + resident_title_lifetime : BridgeClock::time_point{};
        if (reply_frame) *reply_frame = snapshot;
        status_frame.swap(snapshot);
        ++status_revision;
        return true;
    }

    void observe_resident_ack(std::string_view request, silverfish::native_save_scope::TitleResult outcome)
    {
        native_resident_ack = "ack\t";
        native_resident_ack.append(request).append(outcome.accepted ? "\taccepted\t" : "\terror\t");
        append_status_field(native_resident_ack, outcome.message);
        native_resident_ack.push_back('\n');
        native_resident_next_sample = {};
    }

    void dispatch_reload_fixture(std::int64_t ticket, std::span<const std::string_view> fields,
                                 std::string_view snapshot, RC::Unreal::UEngine* engine)
    {
        namespace reload = silverfish::native_guest_reload_input;
        namespace startup = silverfish::native_title_startup;
        if (!claim_native_command(ticket, NativeCommand::reload_fixture,
                                  fields.size() == 3 && resident_status_sequence(snapshot) > 0)) return;

        auto* world = startup::command_world(engine);
        const auto map = silverfish::session_observation::world_package(world);
        const auto proof = reload::probe_ordinary(world, fields[2]);
        observe_resident_ack(fields[0], {proof.accepted, false, proof.message});
        std::shared_ptr<const std::string> frame;
        tick_native_resident_guest(engine, &frame);
        if (frame && proof.accepted)
        {
            std::string reply{*frame};
            reply.append("native-guest-reload-fixture\t").append(map).push_back('\t');
            append_status_field(reply, fields[2]);
            reply.append("\t").append(std::to_string(proof.sequence)).append("\t").append(std::to_string(proof.wrappers)).push_back('\n');
            publish_reply_frame(ticket, std::make_shared<const std::string>(std::move(reply)));
        }
        else if (frame)
            publish_reply_frame(ticket, std::move(frame));
        else
        {
            std::string error{"native-resident-guest-reply\t1\t"};
            error.append(fields[0]).append("\t").append(fields[1]).append("\t");
            error.append(std::to_string(resident_status_sequence(snapshot)))
                .append("\terror\t-\tThe native guest reload receipt was unavailable\n");
            publish_reply_frame(ticket, std::make_shared<const std::string>(std::move(error)));
        }
    }

    std::optional<std::size_t> read_reload_debits(std::string_view text,
        std::span<silverfish::native_guest_item::ReloadAmmoDebit> entries)
    {
        std::size_t count = 0;
        while (count < entries.size())
        {
            const auto separator = text.find(';');
            const auto row = text.substr(0, separator);
            const auto first = row.find(',');
            const auto last = row.rfind(',');
            if (first != 32 || last == first) return {};
            const auto before = title_number<std::int32_t>(row.substr(first + 1, last - first - 1));
            const auto after = title_number<std::int32_t>(row.substr(last + 1));
            if (!before || !after || *after < 0 || *after >= *before) return {};
            entries[count++] = {row.substr(0, first), *before, *after};
            if (separator == text.npos) return count;
            text.remove_prefix(separator + 1);
        }
        return {};
    }

    void dispatch_reload_projection(std::int64_t ticket, std::span<const std::string_view> fields,
                                    std::string_view snapshot, RC::Unreal::UEngine* engine)
    {
        const bool switched = fields.size() == 21;
        if (!claim_native_command(ticket, NativeCommand::reload_project,
                                  (fields.size() == 17 || switched) && resident_status_sequence(snapshot) > 0)) return;
        namespace items = silverfish::native_guest_item;
        const auto revision = title_number<std::uint64_t>(fields[11]);
        const auto before = title_number<std::int32_t>(fields[12]);
        const auto after = title_number<std::int32_t>(fields[13]);
        const auto reserve_before = title_number<std::int32_t>(fields[14]);
        const auto reserve_after = title_number<std::int32_t>(fields[15]);
        const auto previous_rounds = switched ? title_number<std::int32_t>(fields[18]) : before;
        const bool underbarrel = fields[10] == "loki";
        std::array<items::ReloadAmmoDebit, 64> debits;
        const auto count = read_reload_debits(fields[16], debits);
        auto* world = silverfish::native_title_startup::command_world(engine);
        std::string_view error = "guest_reload_projection_invalid";
        std::string clip;
        if (revision && before && after && reserve_before && reserve_after && previous_rounds && count &&
            native_scope_id(fields[7]) && (underbarrel || fields[10] == "primary") &&
            (!switched || silverfish::content_paths::item_class(fields[17], 512)))
        {
            items::ReloadProjection projection{fields[3], fields[4], fields[2], fields[5], fields[6], fields[8], fields[9],
                *revision, *before, *after, *reserve_before, *reserve_after, underbarrel,
                std::span{debits}.first(*count)};
            if (switched)
            {
                projection.previous_ammo = fields[17];
                projection.previous_rounds = *previous_rounds;
                projection.returned_guid = fields[19];
                projection.returned_row = fields[20];
            }
            // Match the whole command except its local mailbox ticket and verb.
            std::string receipt_key;
            for (const auto value : fields.subspan(2))
            {
                receipt_key.append(value);
                receipt_key.push_back('\t');
            }
            projection.receipt_key = receipt_key;
            error = items::project_ordinary_reload(world, projection);
            if (error.empty())
                clip = silverfish::native_guest_reload_view::play(world, fields[4], fields[2], fields[6],
                    fields[8], *before, underbarrel);
        }

        std::string reply{"native-guest-reload-projection\t1\t"};
        append_status_field(reply, fields[0]);
        for (const auto value : fields.subspan(2, 7))
        {
            reply.push_back('\t');
            append_status_field(reply, value);
        }
        reply.append("\t").append(fields[11]);
        if (error.empty() || error == items::reload_projection_replayed)
        {
            reply.append(error.empty() ? "\taccepted\tstock guest ammunition projected\t" :
                                         "\taccepted\tstock guest ammunition already projected\t");
            reply.append(fields[13]).append("\t").append(fields[15]).push_back('\t');
            append_status_field(reply, clip.empty() ? "-" : clip);
        }
        else reply.append("\terror\t").append(error).append("\t-\t-\t-");
        reply.push_back('\n');
        publish_reply_frame(ticket, std::make_shared<const std::string>(std::move(reply)));
    }

    void dispatch_guest_inventory(std::int64_t ticket, NativeCommand action,
        std::span<const std::string_view> fields, std::string_view snapshot, RC::Unreal::UEngine* engine,
        const std::shared_ptr<const std::string>& body)
    {
        namespace items = silverfish::native_guest_item;
        namespace census = silverfish::session_observation;
        const bool capture = action == NativeCommand::inventory_capture;
        if (!claim_native_command(ticket, action, fields.size() == (capture ? 7 : 8))) return;

        std::string_view failure = "guest_inventory_bootstrap_scope_unavailable";
        std::string_view outcome = "error";
        std::string captured;
        const auto revision = capture ? std::nullopt : title_number<std::uint64_t>(fields[7]);
        auto* world = silverfish::native_title_startup::command_world(engine);
        if (resident_status_sequence(snapshot) && world && native_scope_id(fields[2]) &&
            native_scope_id(fields[3]) && native_scope_id(fields[5]) &&
            !fields[4].empty() && fields[4].size() <= guest_interaction_area_limit &&
            !fields[6].empty() && fields[6].size() <= guest_interaction_pawn_limit)
        {
            try
            {
                if (capture)
                {
                    const auto observed = census::observe_host_roster(world, fields[4]);
                    if (observed.roster)
                    {
                        const auto& guests = observed.roster->guests;
                        const auto owner = std::ranges::find(guests, fields[6], &census::RosterMember::pawn_name);
                        census::Pawn pawn;
                        if (owner != guests.end() && owner->state == census::RosterMemberState::ready &&
                            census::read_pawn(world, owner->pawn, true, pawn) && pawn.save)
                        {
                            auto* detached = pawn.save;
                            if (snapshot.contains("\nnative-resident-host-status\t1\n"))
                            {
                                const auto id = fields[5];
                                std::string character{id};
                                for (const auto offset : {20, 16, 12, 8}) character.insert(offset, 1, '-');
                                census::Pawn host;
                                detached = census::read_pawn(world, observed.roster->pawn, true, host)
                                    ? silverfish::native_host_guest_save::find_live(*observed.roster, host.save,
                                        silverfish::native_save_scope::selected_id(), character, fields[6])
                                    : nullptr;
                            }
                            if (detached == pawn.save)
                            {
                                auto result = items::capture_inventory_bootstrap(pawn.actor, detached);
                                failure = result.reason;
                                captured = std::move(result.body);
                                if (failure.empty() && !captured.empty() && captured.size() <= items::inventory_bootstrap_max_bytes)
                                    outcome = "captured";
                                else if (failure.empty()) failure = "guest_inventory_bootstrap_body_unavailable";
                            }
                        }
                    }
                }
                else if (revision && *revision > 0 && *revision < (1ULL << 53) && body && !body->empty())
                {
                    failure = items::apply_inventory_bootstrap(world,
                        {fields[2], fields[3], fields[4], fields[5], fields[6]}, *body);
                    if (failure == "guest_inventory_bootstrap_already_applied") outcome = "already_applied";
                    else if (failure.empty()) outcome = "applied";
                }
            }
            catch (const std::exception&)
            {
                failure = "guest_inventory_bootstrap_native_failure";
            }
        }

        std::string receipt{"native-guest-inventory-bootstrap-reply\t1"};
        for (const auto field : fields.first(7))
        {
            receipt.push_back('\t');
            append_status_field(receipt, field);
        }
        receipt.append("\t").append(capture ? "-" : fields[7]).append("\t").append(outcome).push_back('\t');
        append_status_field(receipt, failure.empty() ? "-" : failure);
        receipt.push_back('\n');
        if (outcome == "captured") receipt.append(captured);
        publish_reply_frame(ticket, std::make_shared<const std::string>(std::move(receipt)));
    }

    silverfish::native_save_scope::TitleResult run_resident_host_guest(NativeCommand action, const NativeFields& fields,
        RC::Unreal::UWorld* world, const silverfish::native_host_resume::OrdinaryObservation& observation)
    {
        namespace guests = silverfish::native_host_guest_save;
        namespace save = silverfish::native_save_scope;
        const auto refuse = [](std::string_view message) { return save::TitleResult{false, false, message}; };
        if (!observation.roster || !observation.connection ||
            observation.phase != silverfish::session_observation::Phase::hosting) return refuse("host_guest_scope_unavailable");
        const auto& roster = *observation.roster;
        auto* stock = observation.connection->pawns.front().save;
        const auto scope = observation.scope;
        const auto& value = fields.values;

        if (action == NativeCommand::host_guest_bind)
        {
            const bool near_host = (fields.count == 8 || fields.count == 9 || fields.count == 12) &&
                value[fields.count - 1] == "near-host";
            const auto count = fields.count - (near_host ? 1 : 0);
            std::optional<guests::CreatorProfile> creator;
            std::string_view generation;
            if (count == 11 && value[7] == "creator" && !value[8].empty() && value[8].size() <= 256 &&
                !value[9].empty() && value[9].size() <= 1280 && !value[10].empty() && value[10].size() <= 1000)
                creator = guests::CreatorProfile{value[8], value[9], value[10]};
            else if (count == 8 && stock_generation(value[7]))
                generation = value[7];
            else if (count != 7 && !(count == 8 && value[7] == "-"))
                return refuse("The native guest save generation or creator profile did not match");

            std::optional<double> health;
            if (value[6] != "-")
            {
                double amount{};
                const auto* end = value[6].data() + value[6].size();
                const auto parsed = std::from_chars(value[6].data(), end, amount);
                if (parsed.ec != std::errc{} || parsed.ptr != end || !std::isfinite(amount))
                    return refuse("The saved guest health did not match");
                health = amount;
            }
            const guests::BindRequest request{scope, value[5], value[2], value[3], value[4], generation, health, creator};
            const auto bound = guests::bind(roster, stock, request);
            if (!bound.save) return refuse(bound.reason);
            const auto arrival = silverfish::native_host_resume::place_ordinary_returning_guest(roster, request, bound.save);
            // Admission owns placement. A fresh seat can attach a save retained
            // in memory, and party travel can supply a specific destination.
            if (arrival == "native guest save bound" && bound.attached && near_host)
            {
                std::string_view diagnostic;
                const bool placed = silverfish::native_host_travel::place_joining_guest(roster, request.pawn, diagnostic);
                return {true, true, placed ? "guest_join_near_host" :
                    diagnostic.empty() ? "guest_join_stock_spawn" : diagnostic};
            }
            return {true, true, arrival};
        }
        if (action == NativeCommand::host_guest_retain && fields.count == 4)
            return guests::retain(roster, stock, scope, value[3], value[2]);
        if (action == NativeCommand::host_guest_capture && fields.count == 4 && stock_generation(value[3]))
            return guests::capture(roster, stock, scope, {}, value[2], value[3]);
        if (action == NativeCommand::host_guest_capture_retained && fields.count == 4 && stock_generation(value[3]))
            return guests::capture(roster, stock, scope, value[2], {}, value[3]);
        if (action == NativeCommand::host_guest_release_retained && fields.count >= 4 &&
            fields.count <= 10 && fields.count % 2 == 0)
        {
            for (std::size_t index = 2; index < fields.count; index += 2)
                if (!stock_generation(value[index + 1])) return refuse("The retained guest generation did not match");
            bool changed{};
            for (std::size_t index = 2; index < fields.count; index += 2)
            {
                const auto released = guests::release_retained(roster, stock, scope, value[index], value[index + 1]);
                changed |= released.mutated;
                if (!released.accepted) return {false, changed, released.message};
            }
            return {true, changed, "retained guest saves released"};
        }
        if (action == NativeCommand::resident_host_capture && stock_generation(value[2]))
        {
            const auto paired = fields.count > 3;
            if (paired && (fields.count < 6 || fields.count % 2 != 0 || value[3] != "-" ||
                (fields.count - 4) / 2 != roster.guests.size()))
                return refuse("host_save_capture_guest_plan");
            if (!paired && !roster.guests.empty()) return refuse("host_save_capture_guest_plan");
            for (std::size_t index = 4; index < fields.count; index += 2)
            {
                if (!stock_generation(value[index + 1]) || value[index + 1] == value[2] ||
                    std::ranges::none_of(roster.guests, [&](const auto& guest) { return guest.pawn_name == value[index]; }))
                    return refuse("host_save_capture_guest_plan");
                for (std::size_t prior = 4; prior < index; prior += 2)
                    if (value[index] == value[prior] || value[index + 1] == value[prior + 1])
                        return refuse("host_save_capture_guest_plan");
            }
            const auto saved = silverfish::native_host_resume::capture_ordinary(world, scope, value[2], roster.map);
            if (!saved.accepted) return saved;
            for (std::size_t index = 4; index < fields.count; index += 2)
            {
                const auto guest_saved = guests::capture(roster, stock, scope, {}, value[index], value[index + 1]);
                if (!guest_saved.accepted) return {false, true, guest_saved.message};
            }
            return saved;
        }
        return refuse("The native host guest command arguments did not match");
    }

    silverfish::native_save_scope::TitleResult run_wipe_travel(RC::Unreal::UWorld*, const NativeFields&);

    silverfish::native_save_scope::TitleResult run_resident_host(NativeCommand action,
        const NativeFields& fields, RC::Unreal::UEngine* engine)
    {
        namespace host = silverfish::native_host_resume;
        namespace save = silverfish::native_save_scope;
        namespace startup = silverfish::native_title_startup;
        namespace creator = silverfish::native_stock_creator;
        namespace guests = silverfish::native_host_guest_save;
        namespace zone = silverfish::native_zone;
        const auto reject = [](std::string_view message) { return save::TitleResult{false, false, message}; };
        const auto& value = fields.values;
        if (action == NativeCommand::resident_host_capture || host_guest_command(action))
        {
            auto* world = startup::command_world(engine);
            const auto observation = host::observe_ordinary(world, std::nullopt);
            return observation ? run_resident_host_guest(action, fields, world, *observation)
                               : reject("host_guest_scope_unavailable");
        }
        if (fields.count < 3 || !native_scope_id(value[2])) return reject("The co-op save scope did not match");
        const auto input = startup::command_context(engine);
        const auto scope = value[2];
        if (action == NativeCommand::resident_host_friendly_fire)
        {
            if (fields.count != 4 || (value[3] != "0" && value[3] != "1"))
                return reject("native_friendly_fire_arguments");
            const bool enabled = value[3] == "1";
            if (save::selected_id() != scope || !host::ordinary_active())
                return reject("native_friendly_fire_host_unavailable");
            if (!death::set_resident_friendly_fire(startup::command_world(engine), scope, enabled) && enabled)
                return reject("native_friendly_fire_host_unavailable");
            resident_friendly_fire_scope = enabled ? std::string{scope} : std::string{};
            return {true, true, enabled ? "native_friendly_fire_enabled" : "native_friendly_fire_disabled"};
        }
        if (action == NativeCommand::resident_host_travel_release && fields.count == 4)
        {
            const auto ticket = unsigned_field(value[3]);
            if (ticket && *ticket && zone::release_resident_request(startup::command_world(engine), scope, *ticket))
                return {true, true, "zone travel request released"};
            return reject("exit_crossing_unavailable");
        }
        if (action == NativeCommand::resident_host_recovery_travel)
            return run_wipe_travel(startup::command_world(engine), fields);
        if (action == NativeCommand::resident_host_matrix_travel)
        {
            constexpr std::size_t first_guest = 8;
            std::array<guests::TravelSave, resident_travel_guest_limit> saves;
            if (fields.count < first_guest || fields.count > first_guest + 2 * saves.size() ||
                (fields.count - first_guest) % 2 || !stock_generation(value[7]))
                return reject("matrix_travel_arguments_invalid");
            const auto count = (fields.count - first_guest) / 2;
            for (std::size_t i = 0; i < count; ++i)
            {
                const auto index = first_guest + 2 * i;
                if (value[index].size() != 36 || !stock_generation(value[index + 1]))
                    return reject("matrix_travel_arguments_invalid");
                saves[i] = {value[index], value[index + 1]};
            }
            return host::change_ordinary_matrix(startup::command_world(engine), scope, value[3], value[4], value[5],
                value[6], value[7], std::span{saves}.first(count));
        }
        if (action == NativeCommand::resident_host_dream_travel)
        {
            constexpr auto first_guest = resident_dream_first_guest;
            std::array<guests::TravelSave, resident_travel_guest_limit> saves;
            if (fields.count < first_guest || fields.count > first_guest + 2 * saves.size() ||
                (fields.count - first_guest) % 2 || !stock_generation(value[10]))
                return reject("scripted_travel_dream_arguments_invalid");
            const auto remaining = value[9] == "-" ? std::nullopt : title_number<std::int32_t>(value[9]);
            if (value[9] != "-" && !remaining) return reject("scripted_travel_dream_arguments_invalid");
            const auto count = (fields.count - first_guest) / 2;
            for (std::size_t i = 0; i < count; ++i)
            {
                const auto index = first_guest + 2 * i;
                if (value[index].size() != 36 || !stock_generation(value[index + 1]))
                    return reject("scripted_travel_dream_arguments_invalid");
                saves[i] = {value[index], value[index + 1]};
            }
            return host::change_ordinary_dream(startup::command_world(engine), scope, value[3], value[4], value[5],
                value[6] == "-" ? std::string_view{} : value[6], value[7], value[8], remaining, value[10],
                std::span{saves}.first(count));
        }
        if (action == NativeCommand::resident_host_scripted_travel &&
            fields.count >= resident_travel_first_guest &&
            fields.count <= resident_travel_first_guest + 2 * resident_travel_guest_limit &&
            (fields.count - resident_travel_first_guest) % 2 == 0)
        {
            const bool inspect_same_map = value[8] == "-" && fields.count == 9 && value[3] == value[4];
            if (!inspect_same_map && !stock_generation(value[8])) return reject("travel_source_changed");
            std::array<guests::TravelSave, resident_travel_guest_limit> saves;
            const auto count = (fields.count - resident_travel_first_guest) / 2;
            for (std::size_t i = 0; i < count; ++i)
            {
                const auto index = resident_travel_first_guest + 2 * i;
                if (value[index].size() != 36 || !stock_generation(value[index + 1]))
                    return reject("travel_source_changed");
                saves[i] = {value[index], value[index + 1]};
            }
            return host::change_ordinary_scripted(startup::command_world(engine), scope, value[6], value[7],
                value[3], value[4], value[5], value[8], std::span{saves}.first(count));
        }
        if (action == NativeCommand::resident_host_travel &&
            fields.count >= resident_travel_first_guest &&
            fields.count <= resident_travel_first_guest + 2 * resident_travel_guest_limit &&
            (fields.count - resident_travel_first_guest) % 2 == 0)
        {
            const auto ticket = unsigned_field(value[6]);
            const auto step = value[7] == "-" ? std::nullopt : title_number<std::int32_t>(value[7]);
            if (!ticket || !*ticket || (value[7] != "-" && (!step || *step < 0)) || !stock_generation(value[8]))
                return reject("exit_crossing_unavailable");
            auto* world = startup::command_world(engine);
            const auto request = zone::resident_request(world, scope, *ticket);
            if (!request || request->source != value[3] || request->destination != value[4] ||
                request->entrance != value[5] || request->travel_time_step != step)
                return reject("exit_crossing_unavailable");
            std::array<guests::TravelSave, resident_travel_guest_limit> saves;
            const auto count = (fields.count - resident_travel_first_guest) / 2;
            for (std::size_t i = 0; i < count; ++i)
            {
                const auto index = resident_travel_first_guest + 2 * i;
                if (value[index].size() != 36 || !stock_generation(value[index + 1]))
                    return reject("travel_source_changed");
                saves[i] = {value[index], value[index + 1]};
            }
            return host::change_ordinary_zone(world, scope, *request, value[8], std::span{saves}.first(count));
        }
        if (action == NativeCommand::resident_host_creator_fixture && fields.count == 4)
        {
            if (!environment_enabled(L"SILVERFISH_COOP_HEADLESS") ||
                !environment_enabled(L"SILVERFISH_COOP_TITLE_FIXTURES"))
                return reject("The private stock Creator controls are unavailable");
            return silverfish::native_stock_creator_fixture::run(startup::command_world(engine), scope, value[3]);
        }
        if (action == NativeCommand::resident_host_return && fields.count == 3)
        {
            auto* world = input ? input->world : startup::command_world(engine);
            if (creator::active())
            {
                const auto observed = creator::observe(world, input);
                if (input && observed && observed->scope == scope &&
                    (observed->stage == creator::Stage::cancelled || observed->stage == creator::Stage::failed))
                    return {true, false, "The stock title is already available"};
                return creator::cancel(world, scope);
            }
            if (!host::ordinary_active() && input && save::selected_id() == scope)
                return {true, false, "The stock title is already available"};
            return host::return_ordinary(world, input, scope);
        }
        if (!input) return reject("The stock host title is unavailable");
        if (action == NativeCommand::resident_host_creator_open && fields.count == 5)
        {
            const auto port = loopback_port(value[4]);
            if (!stock_creator_slot(value[3]) || !port || save::selected_id() != scope || creator::active() ||
                host::ordinary_active() || host::active() || silverfish::native_guest_join::active())
                return reject("The stock Creator needs an idle title and private campaign scope");
            return creator::begin_host(*input, scope, value[3], *port, silverfish::native_zone::creator_destination);
        }
        if (action == NativeCommand::resident_host_resume && (fields.count == 6 || fields.count == 7))
        {
            const auto port = loopback_port(value[5]);
            if (creator::active() || !stock_generation(value[3]) || !silverfish::world_path::package(value[4]) || !port)
                return reject("The stock host generation and map did not match");
            std::optional<double> carry;
            if (fields.count == 7)
            {
                double number{};
                const auto text = value[6];
                const auto end = text.data() + text.size();
                const auto parsed = std::from_chars(text.data(), end, number);
                if (parsed.ec != std::errc{} || parsed.ptr != end || !std::isfinite(number))
                    return reject("The saved eather remainder did not match");
                carry = number;
            }
            return host::begin_ordinary(*input, scope, value[3], value[4], *port, carry);
        }
        if (fields.count != 3) return reject("The native host command arguments did not match");
        switch (action)
        {
            case NativeCommand::resident_host_select:
                if (!creator::active() && !host::ordinary_active() && !host::active() && !silverfish::native_guest_join::active())
                    return save::select_at_title(input->world, scope);
                break;
            case NativeCommand::resident_host_release:
                if (host::ordinary_active())
                {
                    const auto closed = silverfish::native_host_guest_save::close_scope(*input, scope);
                    return closed.accepted ? host::finish_ordinary(*input, scope) : closed;
                }
                if (creator::active())
                {
                    const auto finished = creator::finish(*input, scope);
                    if (!finished.accepted) return finished;
                }
                return save::release_at_title(input->world, input->controller, scope);
            default:
                break;
        }
        return reject("The native host command is unavailable");
    }

    void dispatch_resident_host(std::int64_t ticket, NativeCommand action, const NativeFields& fields,
        std::string_view snapshot, RC::Unreal::UEngine* engine)
    {
        const auto sequence = resident_status_sequence(snapshot);
        if (!claim_native_command(ticket, action, true)) return;
        auto outcome = sequence ? run_resident_host(action, fields, engine)
            : silverfish::native_save_scope::TitleResult{false, false, "The ordinary game status is unavailable"};
        observe_resident_ack(fields.values[0], outcome);
        if (action == NativeCommand::resident_host_capture || host_guest_command(action))
        {
            std::shared_ptr<const std::string> frame;
            tick_native_resident_host(engine, &frame);
            if (frame)
            {
                publish_reply_frame(ticket, std::move(frame));
                return;
            }
            outcome = {false, outcome.mutated, "The native host save receipt was unavailable"};
            observe_resident_ack(fields.values[0], outcome);
        }
        const auto active_scope = silverfish::native_save_scope::selected_id();
        std::string output{"native-resident-host-reply\t1\t"};
        output.append(fields.values[0]).append("\t").append(fields.values[1]).append("\t");
        output.append(std::to_string(sequence)).append(outcome.accepted ? "\taccepted\t" : "\terror\t");
        output.append(active_scope.empty() ? "-" : active_scope).push_back('\t');
        append_status_field(output, outcome.message);
        output.push_back('\n');
        publish_reply_frame(ticket, std::make_shared<const std::string>(std::move(output)));
    }

    silverfish::native_save_scope::TitleResult run_resident_guest(
        NativeCommand action, const NativeFields& fields, RC::Unreal::UEngine* engine, ResidentGuestEvent& event,
        bool native_status)
    {
        namespace save = silverfish::native_save_scope;
        namespace guest = silverfish::native_guest_join;
        namespace title = silverfish::native_title_entry;
        namespace startup = silverfish::native_title_startup;
        namespace phase = silverfish::session_observation;
        const auto reject = [](std::string_view reason) { return save::TitleResult{false, false, reason}; };
        const auto& value = fields.values;
        if (fields.count < 3 || !native_scope_id(value[2]))
            return reject("The co-op save scope did not match");
        if (!native_status && resident_guest_events.size() >= resident_guest_event_limit)
            return reject("The resident guest lifecycle observer is busy");

        if (action == NativeCommand::resident_guest_fade)
        {
            if (!native_status || fields.count != 6 || !native_scope_id(value[3]) || !native_scope_id(value[4]))
                return reject("The scoped guest travel presentation was invalid");
            const auto seat = startup::command_seat(engine);
            return guest::set_travel_cover(seat ? seat->world : startup::command_world(engine),
                seat ? seat->controller : nullptr, value[2], value[3], value[4], value[5]);
        }
        const auto input = action == NativeCommand::resident_guest_return
            ? startup::command_seat(engine) : startup::command_context(engine);
        if (!input && (action != NativeCommand::resident_guest_return || !guest::ordinary_active()))
            return reject("The stock guest controller is unavailable");
        const auto scope = value[2];
        event.scope = scope;
        event.request = value[0];
        switch (action)
        {
            case NativeCommand::resident_guest_select:
                if (fields.count != 3 || guest::active() || silverfish::native_host_resume::active())
                    return reject("Select the private guest scope from the stock title");
                event.kind = "selected";
                return save::select_at_title(input->world, scope);

            case NativeCommand::resident_guest_join:
            {
                const auto port = loopback_port(value[6]);
                const auto plan = parse_native_guest_plan(fields);
                if ((!plan && fields.count != 7) || !port || !native_scope_id(value[3]) || !native_scope_id(value[4]) ||
                    !silverfish::world_path::package(value[5]) || save::selected_id() != scope)
                    return reject("The authenticated guest visit is invalid");
                const auto start = plan ? std::optional{plan->start} : std::nullopt;
                const auto outcome = guest::begin_ordinary(*input, scope, value[3], value[4], value[5], *port, start, value[0]);
                if (!outcome.accepted) return outcome;
                phase::update_phase(phase::PhaseAction::join);
                event.kind = "joined";
                event.session = value[3];
                event.visit = value[4];
                event.map = value[5];
                event.port = *port;
                if (start)
                {
                    event.start = silverfish::native_fresh_clock::WorldStart{
                        start->seed, start->milliseconds, start->static_seed.value_or(std::nullopt)};
                    event.static_seed_present = start->static_seed.has_value();
                }
                if (const auto profile = save::observe_ordinary_guest(input->world, scope))
                {
                    event.instance = profile->instance;
                    event.save = profile->save;
                }
                return outcome;
            }

            case NativeCommand::resident_guest_return:
            {
                const bool pending = native_status && fields.count == 4 && native_scope_id(value[3]);
                const bool covered = !native_status && fields.count == 4 && value[3] == "covered";
                if ((fields.count != 3 && !pending && !covered) || (pending && !guest::ordinary_active()) ||
                    (save::active() && save::selected_id() != scope))
                    return reject("The co-op guest return did not match its save scope");
                save::TitleResult result;
                if (guest::ordinary_active())
                    result = guest::return_ordinary(input ? input->world : startup::command_world(engine), input, scope,
                        pending ? value[3] : std::string_view{});
                else
                {
                    const auto stock = title::observe(*input);
                    if (guest::active() || !stock || !stock->ready()) return reject("The stock guest return is unavailable");
                    result = {true, false, "leaving session"};
                }
                if (!result.accepted || result.message == guest::joined_before_return) return result;
                if (native_status) silverfish::native_session_exit_input::clear_guest();
                phase::update_phase(phase::PhaseAction::leave);
                event.kind = "returning";
                event.covered = covered;
                return {true, result.mutated, "leaving session"};
            }

            case NativeCommand::resident_guest_release:
            {
                if (fields.count != 3 || save::selected_id() != scope)
                    return reject("The co-op save scope did not match");
                if (guest::active())
                {
                    const auto finished = guest::finish_ordinary(*input, scope);
                    if (!finished.accepted) return finished;
                }
                event.kind = "released";
                const auto released = save::release_at_title(input->world, input->controller, scope);
                if (native_status && released.accepted) silverfish::native_session_exit_input::clear_guest();
                return released;
            }

            default:
                return reject("The resident guest command is unavailable");
        }
    }

    void dispatch_resident_guest(std::int64_t ticket, NativeCommand action, const NativeFields& fields,
        std::string_view snapshot, RC::Unreal::UEngine* engine, bool native_status)
    {
        const auto sequence = resident_status_sequence(snapshot);
        if (!claim_native_command(ticket, action, true)) return;
        ResidentGuestEvent event;
        const auto outcome = sequence ? run_resident_guest(action, fields, engine, event, native_status)
            : silverfish::native_save_scope::TitleResult{false, false, "The ordinary game status is unavailable"};
        const auto active_scope = silverfish::native_save_scope::selected_id();
        if (native_status) observe_resident_ack(fields.values[0], outcome);
        else if (outcome.accepted || (event.kind == "released" && outcome.mutated && active_scope.empty()))
        {
            event.message = outcome.message;
            resident_guest_events.emplace_back(std::move(event));
        }
        std::string output{"native-resident-guest-reply\t1\t"};
        output.append(fields.values[0]).append("\t").append(fields.values[1]).append("\t");
        output.append(std::to_string(sequence)).append(outcome.accepted ? "\taccepted\t" : "\terror\t");
        output.append(active_scope.empty() ? "-" : active_scope).push_back('\t');
        append_status_field(output, outcome.message);
        output.push_back('\n');
        publish_reply_frame(ticket, std::make_shared<const std::string>(std::move(output)));
    }

    int take_resident_guest_event(const Lua& lua)
    {
        if (!RC::Unreal::IsInGameThreadRaw() || lua.get_stack_size() != 0 || resident_guest_events.empty()) return 0;
        auto event = std::move(resident_guest_events.front());
        resident_guest_events.pop_front();
        auto* stack = lua.get_lua_state();
        lua_createtable(stack, 0, 14);
        const auto text = [stack](const char* key, std::string_view value) {
            lua_pushlstring(stack, value.data(), value.size());
            lua_setfield(stack, -2, key);
        };
        const auto integer = [stack](const char* key, lua_Integer value) {
            lua_pushinteger(stack, value);
            lua_setfield(stack, -2, key);
        };
        text("kind", event.kind);
        text("scope", event.scope);
        text("request", event.request);
        text("message", event.message);
        if (event.kind == "joined")
        {
            text("session", event.session);
            text("visit", event.visit);
            text("map", event.map);
            integer("port", event.port);
            if (auto* instance = event.instance.Get())
            {
                RC::LuaType::auto_construct_object(lua, instance);
                lua_setfield(stack, -2, "instance");
            }
            if (auto* save = event.save.Get())
            {
                RC::LuaType::auto_construct_object(lua, save);
                lua_setfield(stack, -2, "save");
            }
            if (event.start)
            {
                integer("seed", event.start->seed);
                integer("milliseconds", event.start->milliseconds);
                if (event.start->static_seed) integer("static_seed", *event.start->static_seed);
                else if (event.static_seed_present) text("static_seed", "-");
            }
        }
        else if (event.kind == "returning" && event.covered)
        {
            lua_pushboolean(stack, true);
            lua_setfield(stack, -2, "covered");
        }
        return 1;
    }

    template <std::size_t Count>
    std::optional<std::array<std::string_view, Count>> split_fixed_fields(std::string_view text, char separator)
    {
        std::array<std::string_view, Count> fields;
        for (std::size_t index = 0; index < fields.size(); ++index)
        {
            const auto end = text.find(separator);
            if ((end == text.npos) != (index + 1 == fields.size()) || end == 0 || text.empty()) return {};
            fields[index] = text.substr(0, end);
            if (end != text.npos) text.remove_prefix(end + 1);
        }
        return fields;
    }

    std::optional<door::Outcome> requested_door_pose(const std::array<std::string_view, 10>& fields)
    {
        if (fields.front().size() > 384) return {};
        for (std::size_t index = 1; index <= 3; ++index)
            if (fields[index] != "0" && fields[index] != "1") return {};
        door::Outcome expected{fields[1] == "1", fields[2] == "1", fields[3] == "1"};
        for (std::size_t axis = 0; axis < 3; ++axis)
        {
            const auto angle = title_number<double>(fields[4 + axis]);
            const auto offset = title_number<double>(fields[7 + axis]);
            if (!angle || !offset || !std::isfinite(*angle) || !std::isfinite(*offset) ||
                std::abs(*angle) > 360 || std::abs(*offset) > 10000) return {};
            expected.rotation[axis] = *angle;
            expected.location[axis] = *offset;
        }
        return expected;
    }

    void dispatch_resident_door(std::int64_t ticket, NativeCommand action,
        std::span<const std::string_view> fields, std::string_view status, RC::Unreal::UEngine* engine)
    {
        namespace host = silverfish::native_host_resume;
        namespace guest = silverfish::native_guest_join;
        namespace session = silverfish::session_observation;
        const bool projecting = action == NativeCommand::resident_door_project;
        const bool canceling = action == NativeCommand::resident_door_preview_cancel;
        if (!claim_native_command(ticket, action, projecting ? fields.size() >= 5 : fields.size() == 6)) return;
        const auto sequence = resident_status_sequence(status);
        auto* world = silverfish::native_title_startup::command_world(engine);
        const auto area = session::world_package(world);
        std::string local, rows;
        std::string message = "stock_door_scope_unavailable";
        bool accepted{};
        if (sequence > 0 && world && (projecting || canceling) && area == fields[2])
        {
            const auto visit = split_fixed_fields<4>(fields[3], '@');
            const auto observed = visit ? guest::observe_ordinary(world, std::nullopt) : std::nullopt;
            if (observed && observed->phase == session::Phase::connected && observed->connection &&
                !observed->connection->pawns.empty())
            {
                const auto& connection = *observed->connection;
                const auto lease = guest::ordinary_visit(connection);
                local = connection.pawns.front().name;
                if (lease && std::array{lease->session, lease->visit, lease->scope, std::string_view{local}} == *visit)
                {
                    accepted = true;
                    message = "stock door flags and hinge transform synchronized";
                    const auto seat = resident_door_seat(connection, lease->save);
                    if (canceling)
                    {
                        auto press = unsigned_field(fields[4]);
                        accepted = press && *press > 0 && fields[5].size() <= 384;
                        message = accepted ? "stock door preview released" : "stock_door_preview_scope_unavailable";
                        if (accepted) door::cancel_guest_preview(seat, static_cast<std::uint64_t>(*press), fields[5]);
                    }
                    for (std::size_t index = 4; projecting && index < fields.size(); ++index)
                    {
                        auto request = fields[index];
                        constexpr std::string_view motion_suffix = "|motion";
                        const bool animate = request.ends_with(motion_suffix);
                        if (animate) request.remove_suffix(motion_suffix.size());
                        const auto row = split_fixed_fields<10>(request, '|');
                        const auto expected = row ? requested_door_pose(*row) : std::nullopt;
                        const auto projection = expected
                            ? door::apply(seat, row->front(), *expected, animate) : "stock_door_projection_pose_unavailable";
                        RC::Unreal::UObject* occurrence{};
                        if (projection.empty())
                            if (const auto actual = door::read(seat, row->front(), nullptr, &occurrence))
                            {
                                if (auto* tracked = track_resident_door(row->front(), occurrence)) tracked->pose = actual;
                                append_door_outcome(rows, area, row->front(), *actual);
                                continue;
                            }
                        message.push_back('|');
                        if (projection == "stock_door_projection_stream_unavailable") message.push_back('u');
                        message.append(std::to_string(index - 3));
                    }
                }
            }
        }
        else if (sequence > 0 && world && !projecting && !canceling)
        {
            const bool stock_press = fields[4] == "stock-open" || fields[4] == "stock-closed";
            const bool open = fields[4] == "open" || fields[4] == "stock-open";
            const bool direction = stock_press || open || fields[4] == "closed";
            const auto observed = host::observe_ordinary(world, std::nullopt);
            if (direction && observed && observed->phase == session::Phase::hosting && observed->connection && observed->roster &&
                !observed->connection->pawns.empty())
            {
                const auto& connection = *observed->connection;
                local = connection.pawns.front().name;
                const auto seat = resident_door_seat(connection, connection.pawns.front().save);
                const auto member = std::ranges::find(observed->roster->guests, fields[3],
                                                     &session::RosterMember::pawn_name);
                if (member != observed->roster->guests.end() && fields[2].size() <= 384)
                {
                    auto* save = silverfish::native_host_guest_save::find_live(*observed->roster, seat.save,
                        observed->scope, fields[5], fields[3]);
                    RC::Unreal::UObject* occurrence{};
                    auto* tracked = save && door::read(seat, fields[2], nullptr, &occurrence)
                        ? track_resident_door(fields[2], occurrence) : nullptr;
                    if (tracked)
                    {
                        const auto dispatched = door::dispatch(seat, member->pawn, save, tracked->actor, open);
                        message = dispatched.reason;
                        if (dispatched.stage == door::Stage::settled && dispatched.current)
                        {
                            record_door_pose(seat, *tracked, *dispatched.current, sequence);
                            tracked->pending.reset();
                            append_door_outcome(rows, area, tracked->actor, *tracked->pose, tracked->version);
                            accepted = true;
                        }
                        else if (dispatched.stage == door::Stage::pending && dispatched.goal)
                        {
                            tracked->pending = open;
                            tracked->expires = BridgeClock::now() + std::chrono::seconds{2};
                            for (const auto* part : {&dispatched.goal->rotation, &dispatched.goal->location})
                                for (const auto value : *part)
                                {
                                    message.push_back('|');
                                    silverfish::local_bridge::append_status_number(message, value);
                                }
                            accepted = true;
                        }
                    }
                    else if (stock_press && fields[2].starts_with("stream:") &&
                        save && door::qualified_guest(seat, member->pawn, save))
                    {
                        auto& doors = resident_doors.doors;
                        const auto retained = std::ranges::find(doors, fields[2], &ResidentDoor::actor);
                        const auto path = fields[2].substr(fields[2].find(' ') + 1);
                        const auto room = path.substr(0, path.find('.'));
                        if (retained != doors.end() && retained->awaiting_stream && retained->endpoints &&
                            retained->pose && !retained->pose->locked && !retained->pose->broken &&
                            !silverfish::native_zone::streamed_level_visible(world, room))
                        {
                            auto* hidden = silverfish::native_zone::find_streamed_level_actor(world, path, false);
                            if (hidden && !door::unlocked_hinge(hidden)) message = "stock_door_locked";
                            else
                            {
                                if (retained->pose->open != open)
                                {
                                    retained->pose = (*retained->endpoints)[open];
                                    retained->version = std::max(static_cast<std::uint64_t>(sequence), retained->version + 1);
                                }
                                append_door_outcome(rows, area, retained->actor, *retained->pose, retained->version);
                                message = "stock hinged door outcome retained";
                                accepted = true;
                            }
                        }
                    }
                }
            }
        }
        std::string reply{"native-stock-interaction-reply\t1\t"};
        reply.append(fields[0]).append(projecting ? "\tconnected\t" : "\thosting\t").append(area).push_back('\t');
        reply.append(std::to_string(sequence)).push_back('\t');
        append_status_field(reply, local.empty() ? "-" : local);
        reply.append(accepted ? "\taccepted\t" : "\terror\t");
        append_status_field(reply, message);
        reply.push_back('\n');
        reply.append(rows);
        publish_reply_frame(ticket, std::make_shared<const std::string>(std::move(reply)));
    }

    void dispatch_resident_lockpick(std::int64_t ticket, std::span<const std::string_view> fields,
        std::string_view status, RC::Unreal::UEngine* engine)
    {
        constexpr auto command = NativeCommand::resident_lockpick;
        if (!claim_native_command(ticket, command, fields.size() == 12)) return;
        namespace session = silverfish::session_observation;
        auto* world = silverfish::native_title_startup::command_world(engine);
        const auto area = session::world_package(world);
        const auto sequence = resident_status_sequence(status);
        const auto before = title_number<int>(fields[9]);
        const auto flag = [](std::string_view value) { return value == "0" || value == "1"; };
        const auto identity_limit = fields[11] == "crate" ? silverfish::native_loot_crate_input::max_crate_identity : 384;
        std::string local, rows, message = "stock_lockpick_refused_scope";
        if (sequence > 0 && world && area == fields[6] && before && *before > 0 && flag(fields[8]) &&
            flag(fields[10]) && (fields[11] == "door" || fields[11] == "crate") && fields[2].size() <= identity_limit &&
            fields[5].size() == 32 && std::ranges::all_of(fields[5], [](char value) {
                return (value >= '0' && value <= '9') || (value >= 'a' && value <= 'f');
            }))
        {
            const auto observed = silverfish::native_host_resume::observe_ordinary(world, std::nullopt);
            if (observed && observed->phase == session::Phase::hosting && observed->connection && observed->roster &&
                !observed->connection->pawns.empty())
            {
                const auto& connection = *observed->connection;
                local = connection.pawns.front().name;
                const auto seat = resident_door_seat(connection, connection.pawns.front().save);
                const auto member = std::ranges::find(observed->roster->guests, fields[3], &session::RosterMember::pawn_name);
                if (member != observed->roster->guests.end())
                {
                    auto* save = silverfish::native_host_guest_save::find_live(*observed->roster, seat.save,
                        observed->scope, fields[4], fields[3]);
                    if (save && door::qualified_guest(seat, member->pawn, save))
                    {
                        const bool hinged = fields[11] == "door";
                        message = silverfish::native_loot_crate_input::settle_resident_lockpick(world, member->pawn, save,
                            fields[5], fields[2], fields[7], fields[8] == "1", *before, fields[10] == "1", hinged);
                        RC::Unreal::UObject* occurrence{};
                        if (hinged && message.starts_with("unlocked:"))
                            if (const auto pose = door::read(seat, fields[2], nullptr, &occurrence))
                                if (auto* tracked = track_resident_door(fields[2], occurrence))
                                {
                                    record_door_pose(seat, *tracked, *pose, sequence);
                                    tracked->pending.reset();
                                    append_door_outcome(rows, area, fields[2], *pose, tracked->version);
                                }
                    }
                }
            }
        }
        const bool accepted = message.starts_with("locked:") || message.starts_with("unlocked:");
        std::string reply{"native-stock-interaction-reply\t1\t"};
        reply.append(fields[0]).append("\thosting\t").append(area).push_back('\t');
        reply.append(std::to_string(sequence)).push_back('\t');
        append_status_field(reply, local.empty() ? "-" : local);
        reply.append(accepted ? "\taccepted\t" : "\terror\t");
        append_status_field(reply, message);
        reply.push_back('\n');
        reply.append(rows);
        publish_reply_frame(ticket, std::make_shared<const std::string>(std::move(reply)));
    }

    void dispatch_resident_lockpick_project(std::int64_t ticket, std::span<const std::string_view> fields,
        std::string_view status, RC::Unreal::UEngine* engine)
    {
        auto command = NativeCommand::resident_lockpick_project;
        if (!claim_native_command(ticket, command, fields.size() >= 5 && fields.size() <= 7)) return;
        namespace guest = silverfish::native_guest_join;
        namespace session = silverfish::session_observation;
        auto* world = silverfish::native_title_startup::command_world(engine);
        const auto area = session::world_package(world);
        const auto sequence = resident_status_sequence(status);
        std::string local, rows;
        bool accepted{};
        if (sequence > 0 && world && area == fields[2])
        {
            const auto identity = split_fixed_fields<4>(fields[3], '@');
            const auto observed = identity ? guest::observe_ordinary(world, std::nullopt) : std::nullopt;
            if (observed && observed->phase == session::Phase::connected && observed->connection &&
                !observed->connection->pawns.empty())
            {
                const auto& connection = *observed->connection;
                const auto visit = guest::ordinary_visit(connection);
                local = connection.pawns.front().name;
                if (visit && std::array{visit->session, visit->visit, visit->scope, std::string_view{local}} == *identity)
                {
                    auto* pawn = connection.pawns.front().actor;
                    accepted = true;
                    for (const auto actor : fields.subspan(4))
                        if (silverfish::native_loot_crate_input::project_resident_crate_unlock(world, pawn, actor))
                        {
                            append_status_field(rows, actor);
                            rows.push_back('\n');
                        }
                }
            }
        }
        std::string reply{"native-stock-interaction-reply\t1\t"};
        reply.append(fields[0]).append("\tconnected\t").append(area).push_back('\t');
        reply.append(std::to_string(sequence)).push_back('\t');
        append_status_field(reply, local.empty() ? "-" : local);
        reply.append(accepted ? "\taccepted\tunlocked\n" : "\terror\tstock_lockpick_projection_scope\n");
        reply.append(rows);
        publish_reply_frame(ticket, std::make_shared<const std::string>(std::move(reply)));
    }

    struct ResidentEscrow
    {
        RC::Unreal::FWeakObjectPtr world, instance, stock, save;
        std::string scope, slot, crate, character, pawn;
        std::vector<escrow::StockRow> rows;
        bool adopted{}, flushed{}, drop{}, bag{};
        std::string pickup_flag;
        std::uint64_t host_press{};
        std::string host_open_reply;
        std::optional<double> lid_roll;
        loot::JunkSlots junk;
        std::string split_source;
        int split_remaining{};
        std::size_t detached_capacity{};
    };
    thread_local std::vector<ResidentEscrow> resident_escrows;
    struct ResidentDropBodyBinding
    {
        RC::Unreal::FWeakObjectPtr world, stock, actor;
        std::string scope, slot, guid, identity;
        unsigned reference{};
    };
    thread_local std::vector<ResidentDropBodyBinding> resident_drop_bodies;

    bool destroyed_drop_body(const ResidentDropBodyBinding& body)
    {
        auto* actor = body.actor.Get();
        return !actor || actor->IsUnreachable() ||
            silverfish::weather_reflection::flag(actor, STR("bActorIsBeingDestroyed")) == true;
    }

    void append_destroyed_drop_bodies(const world_loot::ResidentSeat& seat,
        std::vector<world_loot::ResidentOwnedMotion>& samples)
    {
        for (const auto& body : resident_drop_bodies)
        {
            if (body.world.Get() != seat.world || body.stock.Get() != seat.save || body.scope != seat.scope ||
                !destroyed_drop_body(body)) continue;
            auto sample = std::ranges::find(samples, body.identity, &world_loot::ResidentOwnedMotion::id);
            if (sample == samples.end()) samples.push_back({.id = body.identity, .gone = true});
            else sample->gone = true;
        }
    }

    template <typename Result>
    struct ResidentMutationReceipt
    {
        RC::Unreal::FWeakObjectPtr world, canonical;
        std::vector<std::string> identity;
        Result result;

        static auto* save(const observation::Snapshot& connection)
        {
            return connection.pawns.empty() ? nullptr : connection.pawns.front().save;
        }

        bool belongs_to(const observation::Snapshot& connection) const
        {
            auto* current = save(connection);
            return current && world.Get() == connection.world && canonical.Get() == current;
        }
    };

    struct ResidentDropClaim
    {
        RC::Unreal::FWeakObjectPtr world, stock;
        std::string scope, slot, drop, operation, character, guid, pawn;
        escrow::ClaimResult result;
        std::string pickup_flag;
    };
    thread_local std::deque<ResidentDropClaim> resident_drop_claims;

    void discard_resident_escrows(RC::Unreal::UWorld* world)
    {
        namespace save = silverfish::native_save_scope;
        std::erase_if(resident_drop_claims, [world](const auto& claim) { return !world || claim.world.Get() != world; });
        std::erase_if(resident_drop_bodies, [world](const auto& body) { return !world || body.world.Get() != world; });
        std::erase_if(resident_escrows, [world](const auto& entry) {
            if (world && entry.world.Get() == world) return false;
            return save::reference_detached_guest_save(entry.instance.Get(), entry.save.Get(), false);
        });
    }

    RC::Unreal::UObject* resident_game_instance(RC::Unreal::UWorld* world)
    {
        if (!world) return nullptr;
        auto* field = world->GetPropertyByNameInChain(STR("OwningGameInstance"));
        auto* property = field ? RC::Unreal::CastField<RC::Unreal::FObjectProperty>(field) : nullptr;
        return property ? property->GetObjectPropertyValue(property->ContainerPtrToValuePtr<void>(world)) : nullptr;
    }

    auto find_resident_escrow(std::string_view slot)
    {
        return std::ranges::find(resident_escrows, slot, &ResidentEscrow::slot);
    }

    bool escrow_belongs_to(const ResidentEscrow& entry, const silverfish::session_observation::HostRoster& roster,
        RC::Unreal::UObject* stock, std::string_view scope)
    {
        return entry.world.Get() == roster.world && entry.stock.Get() == stock && entry.save.Get() &&
            entry.instance.Get() == resident_game_instance(roster.world) && entry.scope == scope;
    }

    std::size_t resident_adopt_rows(std::span<const std::string_view> fields)
    {
        auto offset = 6u;
        if (fields.size() > offset && fields[offset] == "rollover") ++offset;
        if (fields.size() > offset && fields[offset].starts_with("lid=")) ++offset;
        if (fields.size() > offset && fields[offset].starts_with("junk=")) ++offset;
        return offset;
    }

    std::string_view adopt_resident_escrow(const silverfish::session_observation::HostRoster& roster,
        RC::Unreal::UObject* stock, std::string_view scope, std::span<const std::string_view> fields)
    {
        namespace save = silverfish::native_save_scope;
        namespace guests = silverfish::native_host_guest_save;
        const auto pawn = fields[2], crate_name = fields[3], slot = fields[4], character = fields[5];
        if (!stock_generation(slot) || !guests::find_live(roster, stock, scope, character, pawn))
            return "native_loot_outcome_guest_scope_unavailable";
        const bool rollover = fields.size() > 6 && fields[6] == "rollover";
        const auto lid_offset = rollover ? 7u : 6u;
        const bool vehicle = fields.size() > lid_offset && fields[lid_offset].starts_with("lid=");
        const auto angle = vehicle ? title_number<double>(fields[lid_offset].substr(4)) : std::nullopt;
        if (vehicle && !angle) return "native_loot_outcome_vehicle_lid_unavailable";
        const auto junk_offset = lid_offset + static_cast<unsigned>(vehicle);
        const auto rows_offset = resident_adopt_rows(fields);
        auto* crate = loot::find_resident_crate(roster.world, crate_name, vehicle);
        const bool detached_rollover = rollover &&
            (!crate || silverfish::weather_reflection::flag(crate, STR("Looted")) == true);
        const auto rollover_capacity = rollover ? loot::timed_crate_rollover_capacity(roster.world, stock, crate_name, angle) : 0;
        if (rollover && !rollover_capacity) return "native_loot_replenishment_pending";
        const bool detached_first = !crate && !rollover;
        const auto capacity = detached_rollover ? rollover_capacity :
            detached_first ? loot::detached_crate_capacity(roster.world, crate_name, angle) :
            loot::resident_crate_capacity(roster.world, crate, angle);
        const auto typed_count = (fields.size() - rows_offset) / 3;
        if (!capacity || typed_count > capacity)
            return "native_loot_outcome_crate_unavailable";
        loot::JunkSlots junk{};
        if (rows_offset > junk_offset)
        {
            auto selection = loot::parse_resident_junk(fields[junk_offset].substr(5), capacity, typed_count);
            if (!selection) return "native_loot_outcome_junk_unqualified";
            junk = std::move(*selection);
        }
        std::vector<escrow::StockRow> rows;
        for (std::size_t index = rows_offset; index < fields.size(); index += 3)
            rows.push_back({std::string{fields[index]}, std::string{fields[index + 1]}, std::string{fields[index + 2]}});
        if (const auto existing = find_resident_escrow(slot); existing != resident_escrows.end())
        {
            const auto match = [](const auto& a, const auto& b) {
                return a.guid == b.guid && a.class_path == b.class_path && a.text == b.text;
            };
            return existing->adopted && escrow_belongs_to(*existing, roster, stock, scope) && existing->crate == crate_name &&
                existing->character == character && existing->pawn == pawn && existing->lid_roll == angle &&
                existing->junk == junk &&
                std::ranges::equal(existing->rows, rows, match)
                ? "" : "native_loot_outcome_escrow_conflict";
        }

        discard_resident_escrows(roster.world);
        auto* instance = resident_game_instance(roster.world);
        if (!instance || resident_escrows.size() >= 128) return "native_loot_outcome_escrow_capacity";
        const auto prepared = save::prepare_detached_guest_generation(roster.world, roster.controller, roster.pawn, stock, scope, {});
        if (!prepared.save) return prepared.reason;
        ResidentEscrow entry{roster.world, instance, stock, prepared.save, std::string{scope}, std::string{slot},
            std::string{crate_name}, std::string{character}, std::string{pawn}, std::move(rows)};
        entry.lid_roll = angle;
        entry.junk = std::move(junk);
        const RC::Unreal::FWeakObjectPtr source{crate};
        resident_escrows.push_back(std::move(entry));
        if (!save::reference_detached_guest_save(instance, prepared.save, true))
        {
            resident_escrows.pop_back();
            return "native_loot_outcome_escrow_reference";
        }
        auto error = escrow::import_stock_rows(prepared.save, capacity, resident_escrows.back().rows);
        if (error.empty())
        {
            const auto& selection = resident_escrows.back().junk;
            if (detached_rollover)
                error = loot::activate_timed_crate_rollover(roster.world, stock, crate_name, angle, selection);
            else if (detached_first)
                error = loot::remember_detached_crate_roll(roster.world, stock, crate_name, angle, selection);
            else error = loot::adopt_resident_crate(roster.world, crate, roster.pawn, angle);
        }
        if (error.empty())
        {
            resident_escrows.back().adopted = true;
            if (detached_rollover || detached_first) resident_escrows.back().detached_capacity = capacity;
            if (!detached_rollover && !detached_first && rows_offset > junk_offset && crate && source.Get() == crate)
                loot::queue_resident_junk(roster.world, roster.driver, stock, crate, scope, resident_escrows.back().junk);
        }
        else if (save::reference_detached_guest_save(instance, prepared.save, false)) resident_escrows.pop_back();
        else if (vehicle || rollover) return "mutation_unverified_native_loot_outcome_escrow_release";
        return error;
    }

    std::string resident_host_open_body(std::span<const std::string_view> fields, std::string_view area,
        std::string_view error, const loot::ResidentRoll* roll = nullptr, std::span<const escrow::RollRow> rows = {})
    {
        const bool accepted = error.empty();
        const bool lucky = roll && !roll->trait.empty() && roll->trait != "none";
        std::string output;
        append_loot_columns(output, {"native-loot", "open", area, fields[3], fields[2], accepted ? "1" : "0",
            accepted ? "opened" : error, roll && roll->looted ? "1" : "0", lucky ? "1" : "0",
            lucky ? roll->trait : "none", std::to_string(roll ? roll->trait_calls : 0), "0",
            std::to_string(rows.size()), roll && roll->invoked ? "1" : "0",
            accepted ? fields[4] : "-", "0", accepted ? "1" : "0"});
        if (accepted && roll && roll->lid_roll)
            append_loot_columns(output, {"native-loot-lid-target", std::format("{:.6f}", *roll->lid_roll)});
        for (const auto& row : rows) append_resident_loot_item(output, row);
        return output;
    }

    std::string open_resident_host_crate(const silverfish::session_observation::HostRoster& roster,
        RC::Unreal::UObject* stock, std::string_view scope, std::span<const std::string_view> fields)
    {
        namespace save = silverfish::native_save_scope;
        const auto pawn = fields[2], crate_name = fields[3], slot = fields[4];
        const auto serial = title_number<std::uint64_t>(fields[6]);
        const auto refuse = [&](std::string_view detail) { return resident_host_open_body(fields, fields[7], detail); };
        if (fields[7] != roster.map || pawn != roster.pawn_name || !stock_generation(slot) || fields[5] != "memory-escrow" || !serial || !*serial)
            return refuse("native_loot_host_press_scope_unavailable");

        discard_resident_escrows(roster.world);
        if (const auto existing = find_resident_escrow(slot); existing != resident_escrows.end())
        {
            if (escrow_belongs_to(*existing, roster, stock, scope) && existing->character == "host" &&
                existing->pawn == pawn && existing->crate == crate_name && existing->host_press == *serial &&
                !existing->host_open_reply.empty()) return existing->host_open_reply;
            return refuse("native_loot_host_press_escrow_conflict");
        }
        const auto press = door_input::peek_resident_interaction();
        if (!press || press->sequence != *serial || !press->host_crate || !press->host_crate_published ||
            press->pawn != roster.pawn || party_view::downed(roster.world, roster.pawn) ||
            loot::resident_crate_press_name(roster.world, press->component, true) != crate_name)
            return refuse("native_loot_host_press_scope_unavailable");

        auto* instance = resident_game_instance(roster.world);
        if (!instance || resident_escrows.size() >= 128)
        {
            door_input::consume_resident_interaction(*serial);
            return refuse("native_loot_outcome_escrow_capacity");
        }
        const auto prepared = save::prepare_detached_guest_generation(roster.world, roster.controller, roster.pawn,
            stock, scope, {});
        if (!prepared.save || !save::reference_detached_guest_save(instance, prepared.save, true))
        {
            door_input::consume_resident_interaction(*serial);
            return refuse(prepared.save ? "native_loot_outcome_escrow_reference" : prepared.reason);
        }
        auto& entry = resident_escrows.emplace_back(ResidentEscrow{roster.world, instance, stock, prepared.save,
            std::string{scope}, std::string{slot}, std::string{crate_name}, "host", std::string{pawn}, {}});
        entry.host_press = *serial;

        auto roll = loot::open_resident_host_crate(roster.world, *press, stock);
        if (const auto pending = door_input::peek_resident_interaction(); pending && pending->sequence == *serial)
            door_input::consume_resident_interaction(*serial);
        if (!roll || !roll->invoked)
        {
            const auto error = roll && !roll->error.empty() ? roll->error : "native_loot_host_press_scope_unavailable";
            if (save::reference_detached_guest_save(instance, prepared.save, false)) resident_escrows.pop_back();
            return refuse(error);
        }

        auto& opened = *roll;
        std::string error = opened.error;
        if (error.empty() && !opened.looted) error = "native_loot_host_crate_open_unverified";
        std::vector<escrow::RollRow> rows;
        if (error.empty())
        {
            loot::ContainerAddresses outputs{};
            std::ranges::transform(opened.items, outputs.begin(),
                [](const auto* actor) { return reinterpret_cast<std::uintptr_t>(actor); });
            error = escrow::export_stock_roll(opened.crate, outputs, opened.slots, rows);
        }
        if (error.empty())
        {
            entry.rows.reserve(rows.size());
            for (const auto& row : rows) entry.rows.push_back(row.row);
            error = escrow::import_stock_rows(prepared.save, opened.slots, entry.rows);
        }
        if (error.empty() && !loot::retire_resident_roll(roster.world, opened))
            error = "native_loot_host_crate_actor_retirement_unverified";

        entry.adopted = error.empty();
        entry.host_open_reply = resident_host_open_body(fields, roster.map, error, &opened,
            entry.adopted ? std::span<const escrow::RollRow>{rows} : std::span<const escrow::RollRow>{});
        return entry.host_open_reply;
    }

    silverfish::native_save_scope::TitleResult settle_resident_escrows(NativeCommand action,
        const silverfish::session_observation::HostRoster& roster, RC::Unreal::UObject* stock, std::string_view scope,
        std::span<const std::string_view> slots)
    {
        namespace save = silverfish::native_save_scope;
        const bool flushing = action == NativeCommand::resident_crate_flush;
        const bool retiring = action == NativeCommand::resident_runtime_crate_retire;
        for (const auto slot : slots)
        {
            const auto entry = find_resident_escrow(slot);
            if (!stock_generation(slot) || (flushing && entry == resident_escrows.end()) ||
                (entry != resident_escrows.end() && (!escrow_belongs_to(*entry, roster, stock, scope) ||
                    (retiring && entry->crate.find(" runtime:") == std::string::npos))))
                return {false, false, "native_loot_escrow_checkpoint_scope"};
        }

        bool changed{};
        for (const auto slot : slots)
        {
            const auto entry = find_resident_escrow(slot);
            if (entry == resident_escrows.end()) continue;
            if (flushing)
            {
                if (entry->flushed) continue;
                const auto result = save::capture_detached_guest_generation(roster.world, roster.controller, roster.pawn,
                    stock, entry->save.Get(), scope, slot);
                changed |= result.wrote;
                if (!result.capture) return {false, changed, result.reason};
                entry->flushed = true;
            }
            else
            {
                if (!save::reference_detached_guest_save(entry->instance.Get(), entry->save.Get(), false))
                    return {false, changed, "native_loot_escrow_release_unverified"};
                resident_escrows.erase(entry);
                if (!retiring)
                    std::erase_if(resident_drop_bodies, [&](const auto& body) {
                        return body.slot == slot && body.world.Get() == roster.world && body.stock.Get() == stock &&
                            body.scope == scope && destroyed_drop_body(body);
                    });
                changed = true;
            }
        }
        return {true, changed, flushing ? "stock loot escrows verified at checkpoint" : "stock loot escrows released"};
    }

    escrow::ClaimResult claim_resident_escrow(const silverfish::session_observation::HostRoster& roster,
        RC::Unreal::UObject* stock, std::string_view scope, std::span<const std::string_view> fields,
        bool& retained)
    {
        namespace guests = silverfish::native_host_guest_save;
        namespace save = silverfish::native_save_scope;
        const auto pawn = fields[2], crate_name = fields[3], guid = fields[4], slot = fields[5], character = fields[10];
        if (fields[9] != "defer-save" || !stock_generation(slot))
            return {false, "native_loot_claim_visit_unavailable"};
        RC::Unreal::UObject* owner{};
        RC::Unreal::UObject* claimant{};
        if (character == "host")
        {
            if (pawn == roster.pawn_name) { owner = stock; claimant = roster.pawn; }
        }
        else if (const auto member = std::ranges::find(roster.guests, pawn, &silverfish::session_observation::RosterMember::pawn_name);
                 member != roster.guests.end())
        {
            owner = guests::find_live(roster, stock, scope, character, pawn);
            claimant = member->pawn;
        }
        auto* crate = loot::find_resident_crate(roster.world, crate_name, true);
        if (!owner || !claimant) return {false, "native_loot_claim_visit_unavailable"};

        const auto entry = find_resident_escrow(slot);
        RC::Unreal::UObject* scratch{};
        std::size_t detached_capacity{};
        if (entry != resident_escrows.end())
        {
            if (!entry->adopted || entry->drop || entry->bag ||
                !escrow_belongs_to(*entry, roster, stock, scope) || entry->crate != crate_name ||
                std::ranges::find(entry->rows, guid, &escrow::StockRow::guid) == entry->rows.end())
                return {false, "native_loot_claim_escrow_scope"};
            if (!crate)
            {
                detached_capacity = entry->detached_capacity;
                if (!detached_capacity || loot::streamed_crate_roll_status(roster.world, stock, crate_name) !=
                    loot::CrateReplenishment::retained)
                    return {false, "native_loot_claim_visit_unavailable"};
            }
            scratch = entry->save.Get();
        }
        else
        {
            if (!crate)
            {
                detached_capacity = loot::retained_detached_crate_capacity(roster.world, stock, crate_name);
                if (!detached_capacity) return {false, "native_loot_claim_visit_unavailable"};
            }
            const auto loaded = save::prepare_detached_guest_generation(roster.world, roster.controller, roster.pawn,
                stock, scope, slot);
            if (!loaded.save) return {false, loaded.reason};
            scratch = loaded.save;
        }
        if (character != "host")
        {
            const auto kept = guests::retain(roster, stock, scope, character, pawn);
            if (!kept.accepted) return {false, kept.message};
        }
        retained = true;
        return escrow::claim_stock_row(roster.world, claimant, owner, stock, scratch, crate, guid, detached_capacity);
    }

    void append_loot_columns(std::string& output, std::initializer_list<std::string_view> columns)
    {
        bool first = true;
        for (const auto field : columns)
        {
            if (!first) output.push_back('\t');
            append_status_field(output, field);
            first = false;
        }
        output.push_back('\n');
    }

    std::optional<std::array<double, 3>> parse_prop_axes(
        std::span<const std::string_view, 3> fields, double bound)
    {
        std::array<double, 3> result{};
        for (std::size_t index = 0; index < result.size(); ++index)
        {
            const auto value = title_number<double>(fields[index]);
            if (!value || !std::isfinite(*value) || std::abs(*value) > bound) return {};
            result[index] = *value;
        }
        return result;
    }

    std::optional<host_prop::BodyPose> parse_prop_body(std::span<const std::string_view, 12> fields)
    {
        const auto location = parse_prop_axes(fields.subspan<0, 3>(), 1.0e7);
        const auto rotation = parse_prop_axes(fields.subspan<3, 3>(), 360);
        const auto velocity = parse_prop_axes(fields.subspan<6, 3>(), 6000);
        const auto spin = parse_prop_axes(fields.subspan<9, 3>(), 7200);
        if (!location || !rotation || !velocity || !spin) return {};
        return host_prop::BodyPose{*location, *rotation, *velocity, *spin};
    }

    void append_resident_host_prop(std::string& frame, RC::Unreal::UWorld* world)
    {
        std::string latest;
        {
            std::unique_lock lock(mutex, std::try_to_lock);
            if (lock) latest.swap(prop_poses);
        }
        std::string_view records = latest;
        for (int index = 0; index < 4 && !records.empty(); ++index)
        {
            const auto newline = records.find('\n');
            const auto row = records.substr(0, newline);
            const auto full = split_fixed_fields<20>(row, '\t');
            const auto target = full ? std::nullopt : split_fixed_fields<8>(row, '\t');
            records.remove_prefix(newline == records.npos ? records.size() : newline + 1);
            if (!full && !target) continue;
            const auto fields = full ? std::span{*full}.first<8>() : std::span{*target};
            if (!native_scope_id(fields[0])) continue;
            const auto sequence = unsigned_field(fields[1]);
            const auto location = parse_prop_axes(fields.subspan<2, 3>(), 1.0e7);
            const auto rotation = parse_prop_axes(fields.subspan<5, 3>(), 360);
            const auto solved = full ? parse_prop_body(std::span{*full}.subspan<8, 12>()) : std::nullopt;
            if (sequence && *sequence > 0 && *sequence < (1ll << 53) && location && rotation && (!full || solved))
                host_prop::queue_pose(fields[0], {static_cast<std::uint64_t>(*sequence), *location, *rotation, solved});
        }
        host_prop::tick(world);
        frame.append(host_prop::held_rows(world));
    }

    void publish_prop_carry_reply(std::int64_t ticket, std::span<const std::string_view> fields,
        std::string_view phase, std::string_view area, std::string_view sequence, std::string_view error,
        std::optional<host_prop::Result> result = {})
    {
        std::string reply;
        append_loot_columns(reply, {"native-prop-carry-reply", "1", fields[0], fields[1], phase, area,
            sequence, error.empty() ? "accepted" : "error", error.empty() ? "-" : error});
        if (result && error.empty())
        {
            std::string release_pose_tag;
            if (result->release_pose_applied) release_pose_tag = "release-pose";
            else if (!result->release_pose_failure.empty())
                release_pose_tag = std::format("release-pose-failed:{}", result->release_pose_failure);
            if (result->corpse)
                append_loot_columns(reply, {prop_action, area, fields[2], sequence, fields[4], fields[3],
                    result->actor, std::to_string(result->corpse), result->bone});
            else if (result->runtime)
            {
                const auto identity = std::format("runtime:{}", result->runtime);
                if (!release_pose_tag.empty())
                    append_loot_columns(reply, {prop_action, area, fields[2], sequence, fields[4], fields[3],
                        result->actor, identity, release_pose_tag});
                else append_loot_columns(reply, {prop_action, area, fields[2], sequence, fields[4], fields[3],
                    result->actor, identity});
            }
            else if (!release_pose_tag.empty())
                append_loot_columns(reply, {prop_action, area, fields[2], sequence, fields[4], fields[3],
                    result->actor, release_pose_tag});
            else
                append_loot_columns(reply, {prop_action, area, fields[2], sequence, fields[4], fields[3], result->actor});
            if (fields[4] == "grab" && result->remaining_ms > 0)
                append_loot_columns(reply, {"native-prop-carry-held", area, fields[2], sequence, fields[3],
                    result->actor, std::to_string(result->remaining_ms)});
        }
        publish_reply_frame(ticket, std::make_shared<const std::string>(std::move(reply)));
    }

    void dispatch_resident_prop_host(std::int64_t ticket, std::span<const std::string_view> fields,
        std::string_view status, RC::Unreal::UEngine* engine)
    {
        if (!claim_native_command(ticket, NativeCommand::resident_prop_host, resident_prop_host_fields(fields))) return;
        const bool grabbing = fields[4] == "grab";
        namespace host = silverfish::native_host_resume;
        namespace guests = silverfish::native_host_guest_save;
        auto* world = silverfish::native_title_startup::command_world(engine);
        const auto area = observation::world_package(world);
        const auto sequence = unsigned_field(fields[5]);
        const auto pitch = title_number<double>(fields[6]), yaw = title_number<double>(fields[7]);
        const auto scope = fields.last(4);
        const auto reply = [&](std::string_view error, std::optional<host_prop::Result> result = {}) {
            publish_prop_carry_reply(ticket, fields, "hosting", area, fields[5], error, std::move(result));
        };
        if (!world || !resident_status_sequence(status) || !native_scope_id(fields[2]) ||
            !native_scope_id(scope[0]) || !native_scope_id(scope[1]) || !native_scope_id(scope[2]) || !sequence || *sequence <= 0 ||
            *sequence >= (1ll << 53) || !pitch || !yaw || !std::isfinite(*pitch) || !std::isfinite(*yaw) ||
            std::abs(*pitch) > 89.9 || std::abs(*yaw) > 180)
            return reply("stock_prop_carry_arguments");

        const auto live = host::observe_ordinary(world, std::nullopt);
        if (!live || live->phase != observation::Phase::hosting || live->scope != scope[2] || !live->roster ||
            !live->connection || live->connection->pawns.empty()) return reply("stock_prop_carry_host_scope");
        const auto& roster = *live->roster;
        const auto member = std::ranges::find(roster.guests, fields[3], &observation::RosterMember::pawn_name);
        auto* canonical = live->connection->pawns.front().save;
        auto* detached = guests::find_live(roster, canonical, scope[2], scope[3], fields[3]);
        if (!detached || member == roster.guests.end() || member->state != observation::RosterMemberState::ready)
            return reply("stock_prop_carry_guest_scope");
        const host_prop::Scope seat{world, member->pawn, detached, canonical, scope[0], scope[1], scope[2], scope[3], fields[2],
            live->connection->pawns.front().actor};
        const auto serial = static_cast<std::uint64_t>(*sequence);
        host_prop::Result result;
        if (grabbing)
        {
            const auto location = parse_prop_axes(fields.subspan(9, 3).first<3>(), 1.0e7);
            if (!location) return reply("stock_prop_carry_position");
            if (fields.size() == 18)
            {
                const auto corpse = title_number<unsigned>(fields[12]);
                if (!corpse || !*corpse || fields[13].empty()) return reply("stock_prop_carry_corpse");
                result = host_prop::grab(seat, {serial, {}, fields[8], *location, *pitch, *yaw, *corpse, fields[13]});
            }
            else if (fields[12].starts_with("runtime:"))
            {
                const auto identity = title_number<unsigned>(fields[12].substr(8));
                if (!identity || !*identity || *identity > 65535) return reply("stock_prop_carry_runtime_reference");
                result = host_prop::grab(seat, {serial, {}, fields[8], *location, *pitch, *yaw, 0, {}, *identity});
            }
            else result = host_prop::grab(seat, {serial, fields[12], fields[8], *location, *pitch, *yaw});
        }
        else
        {
            std::optional<host_prop::BodyPose> solved;
            if (fields.size() == prop_handoff_fields)
            {
                solved = parse_prop_body(fields.subspan(8, 12).first<12>());
                if (!solved) return reply("stock_prop_carry_release_pose");
            }
            result = host_prop::release(seat, {serial, fields[4] == "throw", *pitch, *yaw, solved});
        }
        const auto error = result.accepted ? std::string_view{} :
            result.status.empty() ? std::string_view{"stock_prop_carry_refused"} : result.status;
        reply(error, std::move(result));
    }

    void dispatch_resident_prop_guest(std::int64_t ticket, NativeCommand action,
        std::span<const std::string_view> fields, std::string_view status, RC::Unreal::UEngine* engine)
    {
        const bool arm = action == NativeCommand::resident_prop_arm;
        if (!claim_native_command(ticket, action, fields.size() == (arm ? 6 : 3))) return;
        const auto raw = fields[arm ? 3 : 2];
        const auto serial = unsigned_field(raw);
        auto* world = silverfish::native_title_startup::command_world(engine);
        const auto area = observation::world_package(world);
        std::string_view error = "stock_prop_carry_guest_scope";
        if (world && resident_status_sequence(status) && serial && *serial > 0 && *serial < (1ll << 53))
        {
            if (arm)
            {
                const auto duration = unsigned_field(fields[5]);
                const auto target = guest_prop::filter_target(world, static_cast<std::uint64_t>(*serial), fields[4]);
                if (target && duration && *duration > 0 && *duration <= 1000 && native_scope_id(fields[2]))
                    error = silverfish::native_interaction_input::arm_resident_prop_movement(
                        target->pawn, target->actor, target->root, fields[2], *duration);
            }
            else if (guest_prop::refuse_ordinary(world, static_cast<std::uint64_t>(*serial))) error = {};
        }
        publish_prop_carry_reply(ticket, fields, "connected", area, raw, error);
    }

    void dispatch_resident_crate(std::int64_t ticket, NativeCommand action,
        std::span<const std::string_view> fields, std::string_view status, RC::Unreal::UEngine* engine)
    {
        namespace host = silverfish::native_host_resume;
        namespace guest = silverfish::native_guest_join;
        namespace session = silverfish::session_observation;
        namespace save = silverfish::native_save_scope;
        const bool rolling = action == NativeCommand::resident_crate_roll;
        const bool opening = action == NativeCommand::resident_host_crate_open;
        const bool projecting = action == NativeCommand::resident_crate_project;
        const bool replenishment = action == NativeCommand::resident_crate_replenishment;
        const bool adopting = action == NativeCommand::resident_crate_adopt;
        const bool recovering_adoption = adopting && fields[1] == "native-loot-recover-outcome";
        const bool claiming = action == NativeCommand::resident_crate_claim;
        const auto size = fields.size();
        const auto adopt_rows = adopting ? resident_adopt_rows(fields) : 0;
        const bool valid = rolling ? size == 4 : opening ? size == 8 : projecting ? size >= 5 && size <= 7
            : replenishment ? size >= 7 && size <= 14
            : recovering_adoption ? size == 6
            : adopting ? size >= adopt_rows && size <= adopt_rows + 21 && (size - adopt_rows) % 3 == 0
            : claiming ? size == 11 : size >= 3 && size <= 18;
        if (!claim_native_command(ticket, action, valid)) return;
        const auto sequence = resident_status_sequence(status);
        auto* world = silverfish::native_title_startup::command_world(engine);
        const auto area = session::world_package(world);
        const auto scope = save::selected_id();
        const bool active = world && sequence > 0 && native_scope_id(scope);
        std::string output;
        ResidentCrateRoll* delivered{};
        if (rolling)
        {
            const auto observed = active ? guest::observe_ordinary(world, std::nullopt) : std::nullopt;
            if (observed && observed->phase == session::Phase::connected && observed->connection &&
                !observed->connection->pawns.empty())
            {
                const auto& connection = *observed->connection;
                const auto visit = guest::ordinary_visit(connection);
                const auto press = title_number<std::uint64_t>(fields[3]);
                const auto now = BridgeClock::now();
                if (visit && press)
                    if (const auto result = std::ranges::find(resident_crate_rolls, *press, &ResidentCrateRoll::sequence);
                        result != resident_crate_rolls.end() && result->expiry > now && result->world.Get() == world &&
                        result->save.Get() == visit->save && result->pawn.Get() == connection.pawns.front().actor &&
                        (result->sent || !result->needs_lid || result->lid_roll || !result->error.empty()) &&
                        result->session == visit->session && result->visit == visit->visit && result->crate == fields[2])
                        delivered = &*result;
            }
            append_resident_crate_reply(output, fields[0], area, fields[2], fields[3], delivered);
        }
        else if (projecting)
        {
            auto tail = status.substr(status.find('\n') + 1);
            tail.remove_prefix(tail.find('\n') + 1);
            if (tail.starts_with("ack\t")) tail.remove_prefix(tail.find('\n') + 1);
            const auto requested = split_fixed_fields<4>(fields[3], '@');
            const auto crate = fields[4];
            const auto vehicle_roll = size > 5 && fields[5] != "-" ? title_number<double>(fields[5]) : std::nullopt;
            const auto occurrence = size == 7 ? fields[6] : std::string_view{};
            const auto observation = active && area == fields[2] && requested &&
                (size == 5 || vehicle_roll || (size == 7 && fields[5] == "-"))
                ? guest::observe_ordinary(world, std::nullopt) : std::nullopt;
            const auto* connection = observation && observation->phase == session::Phase::connected && observation->connection
                ? &*observation->connection : nullptr;
            const auto visit = connection ? guest::ordinary_visit(*connection) : std::nullopt;
            const bool applied = visit && !connection->pawns.empty() &&
                *requested == std::array{visit->session, visit->visit, visit->scope, std::string_view{connection->pawns.front().name}} &&
                tail.starts_with("session\tclient\tconnected\t" + area + "\t") &&
                loot::project_resident_crate(world, connection->pawns.front().actor, crate, vehicle_roll, occurrence);
            observe_resident_ack(fields[0], applied ? save::TitleResult{true, true, "stock crate projected"}
                : save::TitleResult{false, false, "native_loot_crate_input_scope_unavailable"});
            append_loot_columns(output, {"schema", "1"});
            append_loot_columns(output, {"seq", std::to_string(sequence)});
            output.append(native_resident_ack);
            output.append(tail);
            if (applied)
            {
                const auto prefix = "native-loot-crate-state\t" + std::string{crate} + "\t";
                const auto pos = output.find(prefix);
                const auto row = prefix + (vehicle_roll ?
                    std::format("exhausted\t0\t0\t{:.6f}\n", *vehicle_roll) : "exhausted\t0\t-\t-\n");
                if (pos == output.npos) output.append(row);
                else output.replace(pos, output.find('\n', pos) - pos + 1, row);
            }
        }
        else
        {
            const auto observed = active ? host::observe_ordinary(world, std::nullopt) : std::nullopt;
            const auto* connection = observed && observed->phase == session::Phase::hosting &&
                observed->connection && observed->scope == scope ? &*observed->connection : nullptr;
            const bool hosted = connection && !connection->pawns.empty() && observed->roster;
            auto* stock = hosted ? connection->pawns.front().save : nullptr;
            if (replenishment)
            {
                const bool exact = stock && fields[2] == area && fields[3] == scope && native_scope_id(fields[4]) &&
                    fields[5] == observed->connection->pawns.front().name;
                append_loot_columns(output, {"native-loot-replenishment-reply", "1", fields[0],
                    fields[2], fields[3], fields[4], fields[5], exact ? "accepted" : "unavailable"});
                if (exact)
                    for (const auto crate : fields.subspan(6))
                    {
                        using State = loot::CrateReplenishment;
                        const auto state = crate.starts_with("project:")
                            ? loot::streamed_crate_roll_status(world, stock, crate.substr(8))
                            : loot::resident_crate_replenishment(world, stock, crate);
                        const auto status = state == State::replenished ? "replenished" :
                            state == State::retained ? "retained" : state == State::expired ? "expired" : "unavailable";
                        append_loot_columns(output, {"stock-crate", crate, status});
                    }
            }
            else if (opening)
            {
                append_loot_columns(output, {"native-loot-open-reply", "1"});
                append_loot_columns(output, {"ack", fields[0], "accepted", "stock host loot open reported"});
                output.append(stock ? open_resident_host_crate(*observed->roster, stock, scope, fields)
                    : resident_host_open_body(fields, fields[7], "native_loot_host_press_scope_unavailable"));
            }
            else if (adopting)
            {
                using Receipt = ResidentMutationReceipt<std::string>;
                // The worker serializes crate adoption. The receipt belongs to the
                // host world and stock save, even if the guest or crate unloads.
                static thread_local std::optional<Receipt> receipt;
                if (receipt && (!connection || !receipt->belongs_to(*connection))) receipt.reset();
                const std::array identity{fields[0], fields[2], fields[3], fields[4], fields[5], std::string_view{scope}};
                std::string_view error = "native_loot_outcome_host_scope_unavailable";
                if (recovering_adoption)
                {
                    error = receipt && std::ranges::equal(receipt->identity, identity)
                        ? std::string_view{receipt->result} : "native_loot_outcome_receipt_unavailable";
                }
                else if (receipt && receipt->identity.front() == fields[0])
                    error = "native_loot_outcome_command_id_reused";
                else if (stock && native_scope_id(fields[0]))
                {
                    auto& recorded = receipt.emplace(Receipt{world, stock, {identity.begin(), identity.end()},
                        "mutation_unverified_native_loot_outcome_adopt"});
                    recorded.result = adopt_resident_escrow(*observed->roster, stock, scope, fields);
                    error = recorded.result;
                }
                append_loot_columns(output, {"native-loot-outcome-reply", "1", fields[0], "hosting", area,
                    fields[3], fields[4], error.empty() ? "accepted" : "error", error.empty() ? "adopted" : error});
            }
            else if (claiming)
            {
                using Reply = std::shared_ptr<const std::string>;
                using Receipt = ResidentMutationReceipt<Reply>;
                static thread_local std::optional<Receipt> receipt;
                if (receipt && (!connection || !receipt->belongs_to(*connection))) receipt.reset();
                const std::array identity{fields[0], fields[2], fields[3], fields[4], fields[5], fields[6],
                    fields[7], fields[8], fields[9], fields[10], std::string_view{scope}};
                if (fields[1] == "native-loot-claim-recover" || (receipt && receipt->identity.front() == fields[0]))
                {
                    // The exact reply includes the final typed stack or wallet result.
                    // Neither the claimant nor the source crate needs to remain loaded.
                    publish_reply_frame(ticket, receipt && std::ranges::equal(receipt->identity, identity)
                        ? receipt->result : std::make_shared<const std::string>("native-loot-claim-receipt-unavailable\n"));
                    return;
                }
                bool retained{};
                const auto result = stock ? claim_resident_escrow(*observed->roster, stock, scope, fields, retained)
                    : escrow::ClaimResult{false, "native_loot_claim_visit_unavailable"};
                const bool invoked = result.accepted || result.status.starts_with("mutation_unverified_");
                append_loot_columns(output, {"native-pickup-claim-reply", "1"});
                append_loot_columns(output, {"schema", "1"});
                append_loot_columns(output, {"seq", std::to_string(sequence)});
                append_loot_columns(output, {"ack", fields[0], "accepted", "stock loot claim reported"});
                append_loot_columns(output, {"session", "host", "hosting", area,
                    std::to_string(hosted ? observed->connection->clients : 0), "0"});
                append_loot_columns(output, {"native-loot", "claim", area, fields[3], fields[2], result.accepted ? "1" : "0",
                    result.status, "1", "0", "none", "0", "-", "0", invoked ? "1" : "0", fields[5],
                    retained ? "1" : "0", "0"});
                if (result.accepted && result.status == "merged")
                    append_loot_columns(output, {"native-loot-stack-merge", fields[4], result.inventory_guid,
                        std::to_string(result.amount), std::to_string(result.before), std::to_string(result.after)});
                if (result.accepted && result.status == "cash_credited")
                {
                    append_loot_columns(output, {"native-loot-cash", fields[4], std::to_string(result.amount),
                        std::to_string(result.before), std::to_string(result.after)});
                    append_loot_columns(output, {"wallet", std::to_string(result.after)});
                }
                if (result.inventory)
                    append_loot_columns(output, {"native-pickup-inventory-row", result.inventory->guid, result.inventory->text});
                auto reply = std::make_shared<const std::string>(std::move(output));
                if (stock && native_scope_id(fields[0]))
                    receipt = Receipt{world, stock, {identity.begin(), identity.end()}, reply};
                publish_reply_frame(ticket, std::move(reply));
                return;
            }
            else
            {
                auto tail = status.substr(status.find('\n') + 1);
                tail.remove_prefix(tail.find('\n') + 1);
                if (tail.starts_with("ack\t")) tail.remove_prefix(tail.find('\n') + 1);
                const bool same_map = tail.starts_with("session\thost\thosting\t" + area + "\t");
                const auto result = stock && same_map
                    ? settle_resident_escrows(action, *observed->roster, stock, scope, fields.subspan(2))
                    : save::TitleResult{false, false, "native_loot_escrow_checkpoint_scope"};
                observe_resident_ack(fields[0], result);
                append_loot_columns(output, {"schema", "1"});
                append_loot_columns(output, {"seq", std::to_string(sequence)});
                output.append(native_resident_ack);
                output.append(tail);
            }
        }
        if (publish_reply_frame(ticket, std::make_shared<const std::string>(std::move(output))) && delivered)
            delivered->delivered = true;
    }

    bool dispatch_campaign_map_package()
    {
        constexpr auto action = NativeCommand::campaign_map_package;
        if (native_queued.load(std::memory_order_acquire) != action) return false;
        std::int64_t ticket{};
        std::string payload;
        {
            std::unique_lock lock(mutex, std::try_to_lock);
            if (!lock || !attached || state != State::queued || native_queued.load(std::memory_order_relaxed) != action)
                return true;
            ticket = active_ticket;
            payload = command;
        }
        const auto fields = parse_native_command(payload);
        if (!claim_native_command(ticket, action, fields && fields->count == 4 && fields->values[3] == "register")) return true;
        const auto package = fields->values[2];
        const auto status = silverfish::native_zone::cooked_campaign_world_status(package);
        std::string reply;
        append_loot_columns(reply, {"native-map-package-reply", "1", fields->values[0], package, status});
        publish_reply_frame(ticket, std::make_shared<const std::string>(std::move(reply)));
        return true;
    }

    void dispatch_resident_matrix_stock(std::int64_t ticket, std::span<const std::string_view> fields,
        std::string_view status, RC::Unreal::UEngine* engine, const std::shared_ptr<const std::string>& body)
    {
        if (!claim_native_command(ticket, NativeCommand::resident_matrix_stock, fields.size() == 8)) return;
        const auto scope = fields[2], area = fields[3], name = fields[4], operation = fields[5];
        auto* world = silverfish::native_title_startup::command_world(engine);
        const auto current = world && resident_status_sequence(status)
            ? silverfish::native_host_resume::observe_ordinary(world, std::nullopt) : std::nullopt;
        personal_use::MatrixResult result{false, "current_matrix_host_required"};
        if (current && current->phase == observation::Phase::hosting && current->scope == scope &&
            current->map == area && current->roster && current->connection && !current->connection->pawns.empty())
        {
            const auto& pawn = current->connection->pawns.front();
            if (name == pawn.name)
                result = personal_use::operate_resident_matrix(*current->connection, *current->roster, pawn.save, scope, operation,
                    fields[6], fields[7], body ? std::string_view{*body} : std::string_view{});
        }
        std::string reply;
        append_loot_columns(reply, {"native-resident-matrix-stock-reply", "1", fields[0], scope, area, name,
            operation, fields[6], fields[7], result.accepted ? "accepted" : "error", result.status});
        reply.append(result.rows);
        publish_reply_frame(ticket, std::make_shared<const std::string>(std::move(reply)));
    }

    void dispatch_resident_transport_stock(std::int64_t ticket, std::span<const std::string_view> fields,
        std::string_view status, RC::Unreal::UEngine* engine)
    {
        if (!claim_native_command(ticket, NativeCommand::resident_transport_stock, fields.size() == 10)) return;
        auto* world = silverfish::native_title_startup::command_world(engine);
        const auto current = world && resident_status_sequence(status)
            ? silverfish::native_host_resume::observe_ordinary(world, std::nullopt) : std::nullopt;
        const auto quantity = title_number<std::int32_t>(fields[8]);
        personal_use::TransportResult result{false, "current_transport_host_required"};
        if (quantity && current && current->phase == observation::Phase::hosting && current->scope == fields[2] &&
            current->map == fields[3] && current->roster && current->connection && !current->connection->pawns.empty())
        {
            const auto& pawn = current->connection->pawns.front();
            if (pawn.name == fields[4])
                result = personal_use::operate_resident_transport(*current->connection, pawn.save, current->scope,
                    fields[5], fields[6], fields[7], *quantity, fields[9] == "-" ? std::string_view{} : fields[9]);
        }
        std::string reply;
        append_loot_columns(reply, {"native-resident-transport-stock-reply", "1", fields[0], fields[2], fields[3], fields[4],
            fields[5], fields[6], fields[7], result.accepted ? "accepted" : "error", result.status, std::to_string(result.quantity),
            result.payload.empty() ? "-" : result.payload});
        publish_reply_frame(ticket, std::make_shared<const std::string>(std::move(reply)));
    }

    void dispatch_resident_rest_travel(std::int64_t ticket, std::span<const std::string_view> fields,
        std::string_view status, RC::Unreal::UEngine* engine)
    {
        if (!claim_native_command(ticket, NativeCommand::resident_rest_travel, fields.size() == 5)) return;
        auto* world = silverfish::native_title_startup::command_world(engine);
        const auto current = world && resident_status_sequence(status)
            ? silverfish::native_host_resume::observe_ordinary(world, std::nullopt) : std::nullopt;
        std::string_view diagnostic = "scripted_travel_rest_host_unavailable";
        std::optional<silverfish::native_stock_rest::SavedRestRoute> route;
        if (current && current->scope == fields[2] && current->map == fields[3] && current->connection &&
            !current->connection->pawns.empty() && current->connection->pawns.front().name == fields[4])
            route = silverfish::native_stock_rest::inspect_saved_rest(*current, diagnostic);
        std::string reply;
        append_loot_columns(reply, {"native-resident-host-rest-travel-reply", "1", fields[0], fields[2], fields[3],
            fields[4], route ? "ready" : diagnostic, route ? route->destination : "-",
            route && !route->bed.empty() ? route->bed : "-"});
        publish_reply_frame(ticket, std::make_shared<const std::string>(std::move(reply)));
    }

    void dispatch_resident_dream_stock(std::int64_t ticket, std::span<const std::string_view> fields,
        std::string_view status, RC::Unreal::UEngine* engine)
    {
        namespace dream = silverfish::native_dream_travel;
        const bool query = fields.size() == 7 && fields[5] == "route";
        const bool effects = fields.size() == 11 && fields[5] == "effects" && (fields[10] == "use" || fields[10] == "recover");
        if (!claim_native_command(ticket, NativeCommand::resident_dream_stock, query || effects)) return;
        auto* world = silverfish::native_title_startup::command_world(engine);
        const auto host = world && resident_status_sequence(status)
            ? silverfish::native_host_resume::observe_ordinary(world, std::nullopt) : std::nullopt;
        std::string_view result = "native_dream_scope_unavailable";
        std::optional<dream::Route> route;
        dream::Effects settled{};
        if (host && host->scope == fields[2] && host->map == fields[3] && host->connection &&
            !host->connection->pawns.empty() && host->connection->pawns.front().name == fields[4])
        {
            if (query)
            {
                route = dream::inspect(*host, fields[6], result);
                if (route) result = "ready";
            }
            else
            {
                settled = dream::apply(*host, fields[7], fields[6], fields[8], fields[9] == "-" ? "" : fields[9],
                    fields[10] == "use");
                result = settled.status;
            }
        }
        std::string reply;
        append_loot_columns(reply, {"native-resident-dream-stock-reply", "1", fields[0], fields[2],
            fields[3], fields[4], fields[5], fields[6], result});
        if (route)
            append_loot_columns(reply, {route->destination, route->tarot.empty() ? "-" : route->tarot,
                route->return_map, route->return_bed.empty() ? "-" : route->return_bed});
        if (result == "applied")
            append_loot_columns(reply, {fields[7], fields[8], fields[9], std::to_string(settled.before),
                std::to_string(settled.after), std::to_string(settled.presentation_ms)});
        publish_reply_frame(ticket, std::make_shared<const std::string>(std::move(reply)));
    }

    void dispatch_resident_cube_options(std::int64_t ticket, std::span<const std::string_view> fields,
        std::string_view status, RC::Unreal::UEngine* engine)
    {
        if (!claim_native_command(ticket, NativeCommand::resident_cube_options, fields.size() == 5)) return;
        auto* world = silverfish::native_title_startup::command_world(engine);
        const auto current = world && resident_status_sequence(status)
            ? silverfish::native_host_resume::observe_ordinary(world, std::nullopt) : std::nullopt;
        std::optional<std::array<std::uint8_t, silverfish::native_stock_rest::green_factions.size()>> ranks;
        if (current && current->scope == fields[2] && current->map == fields[3] && current->connection &&
            !current->connection->pawns.empty() && current->connection->pawns.front().name == fields[4])
            ranks = silverfish::native_stock_rest::inspect_green_reputation(*current);
        std::string reply;
        append_loot_columns(reply, {"native-resident-green-options-reply", "1", fields[0], fields[2], fields[3],
            fields[4], ranks ? "ready" : "scripted_travel_green_reputation_unavailable",
            ranks ? std::to_string((*ranks)[0]) : "-", ranks ? std::to_string((*ranks)[1]) : "-",
            ranks ? std::to_string((*ranks)[2]) : "-", ranks ? std::to_string((*ranks)[3]) : "-"});
        publish_reply_frame(ticket, std::make_shared<const std::string>(std::move(reply)));
    }

    std::string_view adopt_resident_drop(const silverfish::session_observation::HostRoster& roster,
        RC::Unreal::UObject* stock, RC::Unreal::UObject* pawn, RC::Unreal::UObject* owner,
        std::string_view scope, std::span<const std::string_view> fields)
    {
        namespace save = silverfish::native_save_scope;
        const auto character = fields[3], drop = fields[5], slot = fields[6];
        const auto pickup_flag = fields.size() == 13 ? fields[12] : std::string_view{};
        const auto split_source = fields.size() == 14 ? fields[12] : std::string_view{};
        const auto split_remaining = fields.size() == 14 ? title_number<int>(fields[13]) : std::optional<int>{0};
        if (!split_remaining || (fields.size() == 14 && (split_source.empty() || *split_remaining < 1)))
            return "native_drop_split_source_unqualified";
        const auto quantity = title_number<int>(fields[8]);
        const auto ammo = title_number<int>(fields[9]);
        if (!quantity || !ammo || fields[11].size() > 8192 || !silverfish::content_paths::item_class(fields[10]))
            return "native_drop_item_unavailable";
        if (fields.size() == 13 && (character != "host" || pickup_flag.empty()))
            return "native_buried_pickup_source_unqualified";

        if (const auto existing = find_resident_escrow(slot); existing != resident_escrows.end())
        {
            if (!existing->drop || !escrow_belongs_to(*existing, roster, stock, scope) ||
                existing->crate != drop || existing->character != character || existing->pawn != fields[4] ||
                existing->rows.size() != 1 || existing->rows.front().guid != fields[7] ||
                existing->rows.front().class_path != fields[10] || existing->rows.front().text != fields[11] ||
                existing->pickup_flag != pickup_flag || existing->split_source != split_source ||
                existing->split_remaining != *split_remaining)
                return "native_drop_escrow_conflict";
            return existing->adopted ? "" : "mutation_unverified_native_drop_adoption";
        }
        if (!pickup_flag.empty() &&
            !silverfish::stock_enemy_drops::match_buried_pickup(roster.world, pawn, fields[7], fields[10], pickup_flag))
            return "native_buried_pickup_source_unqualified";

        discard_resident_escrows(roster.world);
        auto* instance = resident_game_instance(roster.world);
        const bool farmhouse = !pickup_flag.empty() && silverfish::stock_enemy_drops::pending_farmhouse_birth(roster.world) &&
            fields[10] == "/Game/Classes/Items/Key_Items/Package_Item_FarmHouse.Package_Item_FarmHouse_C";
        if (!instance || resident_escrows.size() >= (farmhouse ? 129 : 128)) return "native_drop_escrow_capacity";
        const auto prepared = save::prepare_detached_guest_generation(roster.world, roster.controller, roster.pawn,
            stock, scope, {});
        if (!prepared.save) return prepared.reason;
        ResidentEscrow entry{roster.world, instance, stock, prepared.save, std::string{scope}, std::string{slot},
            std::string{drop}, std::string{character}, std::string{fields[4]},
            {{std::string{fields[7]}, std::string{fields[10]}, std::string{fields[11]}}}};
        entry.drop = true;
        entry.pickup_flag = pickup_flag;
        entry.split_source = split_source;
        entry.split_remaining = *split_remaining;
        resident_escrows.push_back(std::move(entry));
        if (!save::reference_detached_guest_save(instance, prepared.save, true))
        {
            resident_escrows.pop_back();
            return "native_drop_escrow_reference";
        }
        auto error = escrow::import_stock_rows(prepared.save, 1, resident_escrows.back().rows);
        if (error.empty())
            error = escrow::adopt_stock_drop(roster.world, pawn, owner, stock, prepared.save, fields[7], *quantity, *ammo, split_source, *split_remaining);
        if (error.empty())
        {
            resident_escrows.back().adopted = true;
            silverfish::stock_enemy_drops::confirm_buried_pickup(roster.world, fields[7], pickup_flag);
        }
        else if (!error.starts_with("mutation_unverified_") &&
            save::reference_detached_guest_save(instance, prepared.save, false))
            resident_escrows.pop_back();
        return error;
    }

    bool resident_local_holds_drop(RC::Unreal::UObject* pawn, RC::Unreal::UObject* actor)
    {
        namespace rf = silverfish::weather_reflection;
        auto* box = rf::object_field(actor, STR("Box"));
        return box && (rf::object_field(pawn, STR("HeldObject")) == actor ||
            rf::object_field(rf::object_field(pawn, STR("PhysicsHandle")), STR("GrabbedComponent")) == box);
    }

    escrow::ClaimResult claim_resident_drop(const silverfish::session_observation::HostRoster& roster,
        RC::Unreal::UObject* stock, RC::Unreal::UObject* pawn, RC::Unreal::UObject* owner,
        std::string_view scope, std::span<const std::string_view> fields)
    {
        namespace save = silverfish::native_save_scope;
        const auto character = fields[3], drop = fields[5], slot = fields[6], guid = fields[7], operation = fields[8];
        const auto pickup_flag = fields.size() == 10 ? fields[9] : std::string_view{};
        discard_resident_escrows(roster.world);
        for (const auto& cached : resident_drop_claims)
        {
            if (cached.world.Get() != roster.world || cached.stock.Get() != stock || cached.scope != scope ||
                cached.slot != slot) continue;
            if (cached.drop != drop || cached.operation != operation || cached.character != character ||
                cached.guid != guid || cached.pickup_flag != pickup_flag || cached.pawn != fields[4])
                return {false, "native_drop_already_claimed"};
            return cached.result;
        }
        if (!pawn || !owner) return {false, "native_drop_owner_unavailable"};

        namespace motion = silverfish::native_stock_prop_motion;
        const auto bound = std::ranges::find(resident_drop_bodies, slot, &ResidentDropBodyBinding::slot);
        RC::Unreal::AActor* body{};
        if (bound != resident_drop_bodies.end())
        {
            if (bound->world.Get() != roster.world || bound->stock.Get() != stock ||
                bound->scope != scope || bound->guid != guid)
                return {false, "native_drop_escrow_scope"};
            body = motion::resolve_stock_drop_body(roster.world, scope, bound->reference);
            if (!body || destroyed_drop_body(*bound)) return {false, "native_drop_unavailable"};
            if (resident_local_holds_drop(roster.pawn, body) ||
                silverfish::native_stock_host_guest_prop::ordinary_guest_holds_item(roster.world, body, stock) ||
                silverfish::native_anomaly_fields::ordinary_observer_holds_item(
                    roster.world, motion::carry_item_body(roster.world, body, true)))
                return {false, "native_drop_held"};
        }

        RC::Unreal::UObject* scratch{};
        if (const auto entry = find_resident_escrow(slot); entry != resident_escrows.end())
        {
            if (!entry->drop || !entry->adopted || !escrow_belongs_to(*entry, roster, stock, scope) || entry->crate != drop ||
                entry->rows.size() != 1 || entry->rows.front().guid != guid || entry->pickup_flag != pickup_flag)
                return {false, "native_drop_escrow_scope"};
            scratch = entry->save.Get();
        }
        else
        {
            const auto loaded = save::prepare_detached_guest_generation(roster.world, roster.controller, roster.pawn,
                stock, scope, slot);
            if (!loaded.save) return {false, loaded.reason};
            scratch = loaded.save;
        }

        if (resident_drop_claims.size() >= 128) resident_drop_claims.pop_front();
        auto& attempt = resident_drop_claims.emplace_back(ResidentDropClaim{roster.world, stock, std::string{scope},
            std::string{slot}, std::string{drop}, std::string{operation}, std::string{character},
            std::string{guid}, std::string{fields[4]}, {false, "mutation_unverified_native_drop_claim"},
            std::string{pickup_flag}});
        attempt.result = escrow::claim_dropped_stock_row(roster.world, pawn, owner, stock, scratch, guid, pickup_flag);
        auto result = attempt.result;
        if (result.accepted)
        {
            if (body)
            {
                body->SetActorEnableCollision(false);
                body->SetActorHiddenInGame(true);
                body->K2_DestroyActor();
            }
            if (bound != resident_drop_bodies.end()) resident_drop_bodies.erase(bound);
            silverfish::stock_enemy_drops::retire_claimed_ordinary_drop(roster.world, roster.pawn, guid);
        }
        else if (!result.status.starts_with("mutation_unverified_")) resident_drop_claims.pop_back();
        return result;
    }

    unsigned bind_resident_drop_body(const silverfish::session_observation::HostRoster& roster,
        RC::Unreal::UObject* stock, std::string_view scope, std::span<const std::string_view> fields)
    {
        namespace motion = silverfish::native_stock_prop_motion;
        const auto slot = fields[6], guid = fields[7], original = fields[8], identity = fields[18];
        discard_resident_escrows(roster.world);
        if (std::ranges::any_of(resident_drop_claims, [&](const auto& claim) {
            return claim.stock.Get() == stock && claim.scope == scope && claim.slot == slot;
        })) return 0;
        const auto prior = std::ranges::find(resident_drop_bodies, slot, &ResidentDropBodyBinding::slot);
        if (prior != resident_drop_bodies.end())
            return prior->stock.Get() == stock && prior->scope == scope && prior->guid == guid &&
                prior->identity == identity && (destroyed_drop_body(*prior) ||
                    motion::resolve_stock_drop_body(roster.world, scope, prior->reference)) ? prior->reference : 0;
        const auto entry = find_resident_escrow(slot);
        if (entry == resident_escrows.end() || !entry->adopted || !entry->drop || !entry->pickup_flag.empty() ||
            !escrow_belongs_to(*entry, roster, stock, scope) || entry->crate != fields[5] ||
            entry->rows.size() != 1 || entry->rows.front().guid != guid) return 0;
        if (resident_drop_bodies.size() >= 64 || !motion::can_publish_adopted_loot(roster.world, scope)) return 0;
        std::array<double, 9> pose{};
        for (std::size_t index = 0; index < pose.size(); ++index)
        {
            const auto number = title_number<double>(fields[9 + index]);
            if (!number || !std::isfinite(*number)) return 0;
            pose[index] = *number;
        }
        const bool local = entry->character == "host";
        RC::Unreal::AActor* actor{};
        if (local)
        {
            if (original == "-" || original.size() > 768) return 0;
            actor = RC::Unreal::Cast<RC::Unreal::AActor>(
                silverfish::native_transport::find_resident_dropped_actor(roster.world, roster.pawn, original));
            auto* box = motion::carry_item_body(roster.world, actor, true);
            if (!box || RC::to_utf8_string(actor->GetClassPrivate()->GetPathName()) != entry->rows.front().class_path ||
                resident_local_holds_drop(roster.pawn, actor))
                return 0;
        }
        else
        {
            if (original != "-") return 0;
            const auto materialized = escrow::materialize_stock_drop(roster.world, roster.pawn, stock, entry->save.Get(), guid, pose);
            if (!materialized.item) return 0;
            actor = RC::Unreal::Cast<RC::Unreal::AActor>(materialized.item->actor);
        }
        const auto reference = motion::publish_stock_drop_body(roster.world, actor, scope);
        if (reference)
            resident_drop_bodies.push_back({roster.world, stock, actor, std::string{scope}, std::string{slot},
                                            std::string{guid}, std::string{identity}, reference});
        else if (!local && actor)
        {
            actor->SetActorEnableCollision(false);
            actor->SetActorHiddenInGame(true);
            actor->K2_DestroyActor();
        }
        return reference;
    }

    void dispatch_resident_drop_escrow(std::int64_t ticket, std::span<const std::string_view> fields,
        std::string_view status, RC::Unreal::UEngine* engine)
    {
        namespace host = silverfish::native_host_resume;
        namespace guests = silverfish::native_host_guest_save;
        namespace session = silverfish::session_observation;
        namespace save = silverfish::native_save_scope;
        const bool adopt = (fields.size() >= 12 && fields.size() <= 14) && fields[2] == "adopt";
        const bool claim = (fields.size() == 9 || (fields.size() == 10 && !fields[9].empty())) && fields[2] == "claim";
        const bool bind = fields.size() == 19 && fields[2] == "bind" && fields[3] == "host" && native_scope_id(fields[18]);
        if (!claim_native_command(ticket, NativeCommand::resident_drop_escrow, adopt || claim || bind)) return;
        auto* world = silverfish::native_title_startup::command_world(engine);
        const auto scope = save::selected_id();
        const auto game = world && resident_status_sequence(status) && native_scope_id(scope)
            ? host::observe_ordinary(world, std::nullopt) : std::nullopt;
        const auto area = session::world_package(world);
        escrow::ClaimResult result{false, "native_drop_owner_unavailable"};
        unsigned reference{};
        if (game && game->phase == session::Phase::hosting && game->roster && game->connection &&
            !game->connection->pawns.empty() && game->scope == scope && native_scope_id(fields[5]) &&
            stock_generation(fields[6]) && (adopt || bind || native_scope_id(fields[8])))
        {
            const auto& roster = *game->roster;
            const auto& local = game->connection->pawns.front();
            auto* pawn = local.actor;
            auto* owner = local.save;
            if (fields[3] == "host")
            {
                if (fields[4] != local.name)
                {
                    const auto prior = adopt && fields.size() == 13 ? find_resident_escrow(fields[6]) : resident_escrows.end();
                    if (prior == resident_escrows.end() || !prior->drop || !prior->adopted || prior->pickup_flag.empty() ||
                        prior->pawn != fields[4] || !escrow_belongs_to(*prior, roster, local.save, scope)) owner = nullptr;
                }
            }
            else
            {
                const auto guest = std::ranges::find(roster.guests, fields[4], &session::RosterMember::pawn_name);
                pawn = guest == roster.guests.end() ? nullptr : guest->pawn;
                owner = pawn ? guests::find_live(roster, local.save, scope, fields[3], fields[4]) : nullptr;
                if (owner)
                {
                    const auto retained = guests::retain(roster, local.save, scope, fields[3], fields[4]);
                    if (!retained.accepted) owner = nullptr;
                }
            }
            if (claim)
            {
                result = claim_resident_drop(roster, local.save, pawn, owner, scope, fields);
                if (result.accepted && owner && owner == local.save)
                    silverfish::native_inventory_view::refresh_ordinary_pickup(*game->connection, owner);
            }
            else if (owner && pawn && adopt)
            {
                const auto error = adopt_resident_drop(roster, local.save, pawn, owner, scope, fields);
                result = {error.empty(), error.empty() ? "adopted" : error};
            }
            else if (owner && pawn && bind)
            {
                reference = bind_resident_drop_body(roster, local.save, scope, fields);
                result = {reference != 0, reference ? "bound" : "native_drop_body_unavailable"};
            }
        }

        std::string reply;
        append_loot_columns(reply, {"native-resident-drop-escrow-reply", "1", fields[0], fields[2], area,
            fields[5], fields[6], result.accepted ? "accepted" : "error", result.status});
        if (reference)
            append_loot_columns(reply, {"native-stock-drop-reference", std::to_string(reference)});
        if (result.accepted && result.inventory)
        {
            append_loot_columns(reply, {"native-pickup-inventory-row", result.inventory->guid, result.inventory->text});
            if (result.status == "merged")
                append_loot_columns(reply, {"native-loot-stack-merge", fields[7], result.inventory_guid,
                    std::to_string(result.amount), std::to_string(result.before), std::to_string(result.after)});
        }
        publish_reply_frame(ticket, std::make_shared<const std::string>(std::move(reply)));
    }

    std::optional<world_loot::ResidentItem> parse_resident_loot_item(std::string_view raw)
    {
        const auto shared = split_fixed_fields<15>(raw, '|');
        const auto owned = shared ? std::nullopt : split_fixed_fields<14>(raw, '|');
        const auto remote = shared || owned ? std::nullopt : split_fixed_fields<13>(raw, '|');
        const auto fields = shared ? std::span<const std::string_view>{*shared}
            : owned ? std::span<const std::string_view>{*owned}
            : remote ? std::span<const std::string_view>{*remote} : std::span<const std::string_view>{};
        if (fields.empty()) return {};
        const auto row = fields.first(13);
        constexpr std::string_view preview{"carry:"};
        const auto mode = row[2];
        if (mode != "carry" && mode != "moving" && mode != "held" && !mode.starts_with(preview)) return {};
        const auto count = title_number<int>(row.back());
        if (!count || *count < 0) return {};
        world_loot::ResidentItem item{row[0], row[1]};
        item.count = *count;
        item.held = mode == "held";
        item.moving = item.held || mode == "moving";
        if (mode.starts_with(preview))
        {
            const auto press = title_number<std::uint64_t>(mode.substr(preview.size()));
            if (!press || !*press || *press >= (std::uint64_t{1} << 53)) return {};
            item.preview_press = *press;
        }
        if (fields.size() > 13)
        {
            constexpr std::string_view prefix{"stock-reference="};
            auto binding = fields[13];
            if (binding.empty()) return {};
            if (binding.starts_with(prefix))
            {
                const auto encoded = split_fixed_fields<2>(binding.substr(prefix.size()), ':');
                if (!encoded) return {};
                const auto reference = title_number<unsigned>((*encoded)[0]);
                const auto ammo = title_number<int>((*encoded)[1]);
                if (!reference || !*reference || *reference > 65535 || !ammo || *ammo < -1) return {};
                item.stock_reference = *reference;
                item.stock_ammo = *ammo;
                if (shared) item.local_actor = fields[14];
            }
            else if (owned) item.local_actor = binding;
            else return {};
        }
        if (shared && item.local_actor.empty()) return {};
        std::size_t index = 3;
        for (auto* group : {&item.position, &item.rotation, &item.scale})
            for (auto& component : *group)
            {
                const auto value = title_number<double>(row[index++]);
                if (!value || !std::isfinite(*value)) return {};
                component = *value;
            }
        return item;
    }

    void dispatch_resident_world_loot(std::int64_t ticket, NativeCommand action,
        std::span<const std::string_view> fields, std::string_view status, RC::Unreal::UEngine* engine, bool host_seat)
    {
        namespace guest = silverfish::native_guest_join;
        namespace session = silverfish::session_observation;
        namespace items = silverfish::native_guest_item;
        const bool frame = action == NativeCommand::resident_world_loot_frame;
        const bool claim = action == NativeCommand::resident_world_loot_claim;
        const bool release = action == NativeCommand::resident_world_drop_release;
        const bool cancel = action == NativeCommand::resident_world_loot_cancel_preview;
        const bool valid = frame ? fields.size() >= 5 && fields.size() <= 69
            : claim ? !host_seat && fields.size() == 12 : cancel ? !host_seat && fields.size() == 7 : fields.size() == 6;
        if (!claim_native_command(ticket, action, valid)) return;
        auto* world = silverfish::native_title_startup::command_world(engine);
        const auto area = fields[frame ? 2 : 4];
        const auto epoch = fields[frame ? 3 : 2];
        const auto metadata = split_fixed_fields<4>(fields[claim ? 6 : frame ? 4 : 5], '@');
        std::string pawn_name, output, body;
        std::string_view error = "world_loot_frame_scope_unavailable";
        if (world && resident_status_sequence(status) > 0 && native_scope_id(epoch) && metadata &&
            native_scope_id((*metadata)[0]) && native_scope_id((*metadata)[1]) && native_scope_id((*metadata)[2]) &&
            area == session::world_package(world))
        {
            const auto host = host_seat ? silverfish::native_host_resume::observe_ordinary(world, std::nullopt) : std::nullopt;
            const auto client = host_seat ? std::nullopt : guest::observe_ordinary(world, std::nullopt);
            const auto* connection = host && host->phase == session::Phase::hosting && host->connection
                ? &*host->connection : client && client->phase == session::Phase::connected && client->connection
                ? &*client->connection : nullptr;
            if (connection && !connection->pawns.empty())
            {
                const auto& pawn = connection->pawns.front();
                const auto visit = host_seat ? std::nullopt : guest::ordinary_visit(*connection);
                auto* save = host_seat ? pawn.save : visit ? visit->save : nullptr;
                const auto pinned = host_seat
                    ? host->roster && host->scope == (*metadata)[2] && pawn.name == (*metadata)[3]
                    : visit && items::inventory_bootstrap_ready(visit->save) &&
                        *metadata == std::array{visit->session, visit->visit, visit->scope, std::string_view{pawn.name}};
                if (save && pinned)
                {
                    pawn_name = pawn.name;
                    const world_loot::ResidentSeat seat{world, pawn.actor, save, (*metadata)[0], (*metadata)[1],
                        area, (*metadata)[2], host_seat};
                    if (frame)
                    {
                        std::vector<world_loot::ResidentItem> rows;
                        rows.reserve(fields.size() - 5);
                        for (const auto raw : fields.subspan(5))
                            if (const auto row = parse_resident_loot_item(raw)) rows.push_back(*row);
                        if (rows.size() == fields.size() - 5)
                        {
                            const auto result = world_loot::apply_resident_frame(seat, epoch, rows);
                            error = result.error;
                            if (error.empty())
                            {
                                if (host_seat)
                                    resident_host_drop_view = {std::string{seat.session}, std::string{seat.visit},
                                        std::string{seat.scope}, std::string{seat.map}};
                                for (const auto& item : result.items)
                                {
                                    if (item.error.empty())
                                        append_loot_columns(body, {"native-world-loot-item", area, epoch, item.id,
                                            pawn_name, item.actor, std::to_string(item.sequence), item.class_path});
                                    else
                                        append_loot_columns(body, {"native-world-loot-projection-error", area, epoch,
                                            item.id, item.class_path, item.error});
                                }
                            }
                        }
                    }
                    else if (release)
                    {
                        if (personal_use::release_resident_dropped_actor(world, pawn.actor, fields[3])) error = {};
                    }
                    else if (native_scope_id(fields[3]))
                    {
                        if (cancel)
                        {
                            const auto press = title_number<std::uint64_t>(fields[6]);
                            if (press && world_loot::cancel_resident_pickup_preview(seat, epoch, fields[3], *press)) error = {};
                        }
                        else if (!claim)
                        {
                            if (world_loot::retire_resident_item(seat, epoch, fields[3])) error = {};
                        }
                        else if (visit && fields[5] == visit->visit && fields[7] == "-")
                        {
                            const auto before = title_number<int>(fields[11]);
                            if (fields[11] == "-" || (before && *before > 0))
                            {
                                const items::InventoryBootstrapVisit owner{visit->session, visit->visit,
                                    visit->map, visit->scope, pawn.name};
                                const auto result = items::apply_ordinary_pickup(world, owner, fields[8], fields[9], fields[10],
                                    before, true, fields[3]);
                                if (result == "added" || result == "present" || result == "merged")
                                {
                                    if (world_loot::retire_resident_item(seat, epoch, fields[3]))
                                    {
                                        silverfish::native_inventory_view::refresh_ordinary_pickup(*connection, save);
                                        error = {};
                                        body = "retired||";
                                        body.append(result);
                                    }
                                    else error = "world_loot_retirement_pending";
                                }
                                else error = result;
                            }
                        }
                    }
                }
            }
        }
        if (frame)
        {
            append_loot_columns(output, {"native-world-loot-frame-reply", "1", fields[0], host_seat ? "hosting" : "connected", area,
                pawn_name.empty() ? "-" : pawn_name, epoch, error.empty() ? "accepted" : "error",
                error.empty() ? "stock world loot synchronized" : error});
            if (error.empty()) output.append(body);
        }
        else
            append_loot_columns(output, {"pickup-presentation-ack", fields[0], error.empty() ? "accepted" : "error",
                error.empty() ? (claim ? std::string_view{body} : cancel ? "stock loot preview reconciled" :
                    release ? "stock drop released" : "stock world loot retired") : error});
        publish_reply_frame(ticket, std::make_shared<const std::string>(std::move(output)));
    }

    void dispatch_resident_equipment(std::int64_t ticket, std::span<const std::string_view> fields,
        std::string_view status, RC::Unreal::UEngine* engine)
    {
        namespace session = silverfish::session_observation;
        namespace host = silverfish::native_host_resume;
        namespace guests = silverfish::native_host_guest_save;
        namespace items = silverfish::native_guest_item;
        if (!claim_native_command(ticket, NativeCommand::resident_equipment_select, fields.size() == 6)) return;
        const auto sequence = resident_status_sequence(status);
        auto* world = silverfish::native_title_startup::command_world(engine);
        const auto area = session::world_package(world);
        const auto operation = fields[5];
        ResidentEquipmentReceipt selected{};
        selected.status = "native_guest_selection_refused_owner";
        int clients{};
        if (world && sequence && fields[2].size() <= 512 && operation.starts_with("op:") &&
            native_scope_id(operation.substr(3)))
        {
            const auto observation = host::observe_ordinary(world, std::nullopt);
            if (observation && observation->phase == session::Phase::hosting && observation->roster &&
                observation->connection && !observation->connection->pawns.empty())
            {
                clients = observation->connection->clients;
                const auto& roster = *observation->roster;
                auto* stock = observation->connection->pawns.front().save;
                auto* save = guests::find_live(roster, stock, observation->scope, fields[4], fields[2]);
                const auto member = std::ranges::find(roster.guests, fields[2], &session::RosterMember::pawn_name);
                if (save && member != roster.guests.end())
                {
                    const auto receipt = std::ranges::find_if(resident_equipment, [&](const auto& prior) {
                        return prior.operation == operation && prior.world.Get() == world && prior.pawn.Get() == member->pawn &&
                            prior.save.Get() == save;
                    });
                    if (receipt != resident_equipment.end())
                    {
                        if (receipt->guid == fields[3]) selected = *receipt;
                        else selected.status = "native_guest_selection_refused_operation_conflict";
                    }
                    else
                    {
                        const auto result = items::select_detached_equipment(member->pawn, save, fields[3]);
                        selected = {world, member->pawn, save, result.actor, std::string{operation}, std::string{fields[3]},
                            result.ammo_class, result.kind, result.status, result.rounds, result.accepted};
                        if (result.accepted || result.status.starts_with("mutation_unverified_"))
                        {
                            if (resident_equipment.size() >= 64) resident_equipment.pop_front();
                            resident_equipment.push_back(selected);
                            if (result.accepted) remember_resident_held(roster, selected);
                        }
                    }
                }
            }
        }
        std::string output{"native-guest-weapon-reply\t1\n"};
        append_loot_columns(output, {"schema", "1"});
        append_loot_columns(output, {"seq", std::to_string(sequence)});
        append_loot_columns(output, {"ack", fields[0], "accepted", "stock guest equipment selection reported"});
        append_loot_columns(output, {"session", "host", "hosting", area, std::to_string(clients), "0"});
        const auto rounds = selected.accepted ? std::to_string(selected.rounds) : "-";
        append_loot_columns(output, {"native-guest-weapon", area, "select", fields[2], fields[3],
            selected.accepted ? "1" : "0", selected.status, "-", "-", rounds, rounds, "-", "-", "-", "-"});
        publish_reply_frame(ticket, std::make_shared<const std::string>(std::move(output)));
    }

    std::optional<silverfish::native_guest_item::ShotVector> parse_shot_vector(std::string_view value);

    void dispatch_resident_throwable(std::int64_t ticket, std::span<const std::string_view> fields,
                                     RC::Unreal::UEngine* engine)
    {
        namespace host = silverfish::native_host_resume;
        namespace guests = silverfish::native_host_guest_save;
        namespace items = silverfish::native_guest_item;
        if (!claim_native_command(ticket, NativeCommand::resident_throwable, fields.size() == 9)) return;
        const auto scope = fields[2], area = fields[3], owner = fields[4], pawn = fields[5];
        const auto serial = fields[6], body = fields[7], operation = fields[8];
        const auto request = split_fixed_fields<7>(body, '|');
        const bool recovering = fields[1].ends_with(resident_combat_read_suffix);
        items::DetachedThrowable result{false, recovering ? "native_guest_flare_refused_receipt_missing"
                                                           : "native_guest_flare_refused_scope"};
        auto* world = silverfish::native_title_startup::command_world(engine);
        if (world && operation.starts_with("op:") && native_scope_id(operation.substr(3)) &&
            unsigned_field(serial).value_or(0) > 0 && request &&
            ((*request)[3] == "0" || (*request)[3] == "1"))
        {
            const auto before = title_number<int>((*request)[2]);
            const auto fuse = title_number<int>((*request)[4]);
            const auto point = parse_shot_vector((*request)[5]);
            const auto angle = parse_shot_vector((*request)[6]);
            std::optional<items::ThrowablePose> pose;
            if (point && angle && std::ranges::all_of(*angle, [](double axis) { return std::abs(axis) <= 360.0; }))
                pose = items::ThrowablePose{*point, *angle};
            const bool valid_pose = pose || ((*request)[5] == "-" && (*request)[6] == "-");
            const auto current = host::observe_ordinary(world, std::nullopt);
            if (valid_pose && before && *before > 0 && fuse && *fuse >= -1 && *fuse <= 60'000 && current &&
                current->phase == observation::Phase::hosting && current->scope == scope && current->map == area &&
                current->connection && !current->connection->pawns.empty() && current->roster)
            {
                const auto& roster = *current->roster;
                auto* canonical = current->connection->pawns.front().save;
                auto* save = guests::find_live(roster, canonical, scope, owner, pawn);
                const auto member = std::ranges::find(roster.guests, pawn, &observation::RosterMember::pawn_name);
                if (save && member != roster.guests.end())
                {
                    std::erase_if(throwable_settlements, [&](const auto& old) {
                        return old.world.Get() != world || !old.pawn.Get() || !old.save.Get();
                    });
                    const auto prior = std::ranges::find_if(throwable_settlements, [&](const auto& row) {
                        // A replacement guest process can reuse a sequence on the retained pawn.
                        return row.world.Get() == world && row.pawn.Get() == member->pawn && row.save.Get() == save &&
                            row.operation == operation;
                    });
                    if (prior != throwable_settlements.end())
                    {
                        if (prior->operation == operation && prior->sequence == serial && prior->request == body)
                            result = prior->reply;
                        else result.status = "native_guest_flare_refused_operation";
                    }
                    else if (!recovering && !party_view::downed(world, member->pawn) &&
                             guests::retain(roster, canonical, scope, owner, pawn).accepted)
                    {
                        if (throwable_settlements.size() >= 64) throwable_settlements.pop_front();
                        auto& record = throwable_settlements.emplace_back(ThrowableSettlement{world, member->pawn, save,
                            std::string{operation}, std::string{serial}, std::string{body},
                            {false, "mutation_unverified_native_guest_flare_throw"}});
                        result = items::throw_detached(member->pawn, save, (*request)[0], (*request)[1], *before,
                            (*request)[3] == "1", *fuse, pose);
                        if (result.accepted || result.status.starts_with("mutation_unverified_")) record.reply = result;
                        else throwable_settlements.pop_back();
                    }
                }
            }
        }
        std::string output;
        append_loot_columns(output, {"native-resident-throwable-reply", "1", fields[0], area, pawn, owner, serial,
            operation, result.accepted ? "accepted" : result.status});
        if (result.accepted)
        {
            // The original stock projectile and its authoritative attribution are retained by Unreal.
            append_loot_columns(output, {"throw", (*request)[0], std::to_string(result.before), std::to_string(result.after),
                result.item_class, result.projectile, std::to_string(result.fuse_ms), (*request)[3]});
        }
        publish_reply_frame(ticket, std::make_shared<const std::string>(std::move(output)));
    }

    void dispatch_resident_weapon_reload(std::int64_t ticket, std::span<const std::string_view> fields,
        std::string_view status, RC::Unreal::UEngine* engine)
    {
        namespace session = silverfish::session_observation;
        namespace host = silverfish::native_host_resume;
        namespace guests = silverfish::native_host_guest_save;
        namespace items = silverfish::native_guest_item;
        const auto count = fields.size();
        const bool explicit_barrel = count == 8;
        const bool underbarrel = explicit_barrel && fields[4] == "loki";
        if (!claim_native_command(ticket, NativeCommand::resident_weapon_reload,
                                  count == 7 || (explicit_barrel && (underbarrel || fields[4] == "primary")))) return;
        const auto requested_round = fields[count - 3];
        const auto sequence = resident_status_sequence(status);
        auto* world = silverfish::native_title_startup::command_world(engine);
        const auto area = session::world_package(world);
        const auto operation = fields.back();
        const auto guid = fields[3];
        items::DetachedReload result{false, "guest_weapon_refused_detached_save"};
        int clients{};
        bool matched{};
        if (world && sequence && fields[2].size() <= 512 &&
            (requested_round == "same-ammo" ||
             (explicit_barrel && silverfish::content_paths::item_class(requested_round, 512))) &&
            operation.starts_with("op:") && native_scope_id(operation.substr(3)))
        {
            const auto observed = host::observe_ordinary(world, std::nullopt);
            if (observed && observed->phase == session::Phase::hosting && observed->roster &&
                observed->connection && !observed->connection->pawns.empty())
            {
                clients = observed->connection->clients;
                const auto& roster = *observed->roster;
                auto* stock = observed->connection->pawns.front().save;
                auto* save = guests::find_live(roster, stock, observed->scope, fields[count - 2], fields[2]);
                const auto member = std::ranges::find(roster.guests, fields[2], &session::RosterMember::pawn_name);
                if (save && member != roster.guests.end())
                {
                    matched = true;
                    const auto prior = std::ranges::find_if(resident_reload_receipts, [&](const auto& entry) {
                        return entry.world.Get() == world && entry.pawn.Get() == member->pawn &&
                            entry.save.Get() == save && entry.operation == operation;
                    });
                    if (prior != resident_reload_receipts.end())
                        result = prior->guid == guid && prior->underbarrel == underbarrel &&
                            prior->requested_round == requested_round ? prior->result
                            : items::DetachedReload{false, "native_guest_weapon_operation_conflict"};
                    else
                    {
                        result = items::reload_detached(member->pawn, save, guid, underbarrel, requested_round);
                        if (result.accepted || result.status.starts_with("mutation_unverified_"))
                        {
                            if (resident_reload_receipts.size() >= 64) resident_reload_receipts.pop_front();
                            resident_reload_receipts.push_back({world, member->pawn, save, std::string{operation},
                                std::string{guid}, std::string{requested_round}, underbarrel, result});
                        }
                        if (result.accepted)
                        {
                            const auto held = std::ranges::find_if(resident_held, [&](const auto& entry) {
                                return entry.world.Get() == world && entry.pawn.Get() == member->pawn &&
                                    entry.save.Get() == save && entry.guid == guid;
                            });
                            if (held != resident_held.end()) held->rounds = result.primary_rounds;
                        }
                    }
                }
            }
        }

        std::string output{"native-guest-weapon-reply\t1\n"};
        append_loot_columns(output, {"schema", "1"});
        append_loot_columns(output, {"seq", std::to_string(sequence)});
        append_loot_columns(output, {"ack", fields[0], matched ? "accepted" : "error",
            matched ? "stock guest reload reported" : "guest_weapon_refused_detached_save"});
        append_loot_columns(output, {"session", "host", "hosting", area, std::to_string(clients), "0"});
        const auto number = [](int value) { return value >= 0 ? std::to_string(value) : "-"; };
        const auto outcome = result.accepted ? (underbarrel ? "underbarrel_equipped" : "equipped") : result.status;
        const auto ammo = result.ammo_class.empty() ? std::string_view{"-"} : std::string_view{result.ammo_class};
        append_loot_columns(output, {"native-guest-weapon", area, "reload", fields[2], guid,
            result.accepted ? "1" : "0", outcome, number(result.before), number(result.after),
            result.accepted ? number(result.after) : "-", result.accepted ? number(result.after) : "-", "-",
            number(result.reserve_before), number(result.reserve_after), ammo,
            result.transfer.empty() ? "-" : result.transfer});
        if (result.accepted && underbarrel)
            append_loot_columns(output, {"native-guest-equipped-weapon", fields[2], guid, result.kind,
                number(result.primary_rounds), "-", result.primary_ammo_class.empty() ? "-" : result.primary_ammo_class,
                number(result.after), ammo});
        else if (result.accepted)
            append_loot_columns(output, {"native-guest-equipped-weapon", fields[2], guid, result.kind,
                number(result.primary_rounds), "-", ammo});
        publish_reply_frame(ticket, std::make_shared<const std::string>(std::move(output)));
    }

    void dispatch_resident_inventory_layout(std::int64_t ticket, std::span<const std::string_view> fields,
        std::string_view status, RC::Unreal::UEngine* engine)
    {
        namespace session = silverfish::session_observation;
        namespace host = silverfish::native_host_resume;
        namespace guests = silverfish::native_host_guest_save;
        namespace items = silverfish::native_guest_item;
        if (!claim_native_command(ticket, NativeCommand::resident_inventory_layout, fields.size() == 6)) return;
        const auto sequence = resident_status_sequence(status);
        auto* world = silverfish::native_title_startup::command_world(engine);
        const auto area = session::world_package(world);
        const auto operation = fields[5], body = fields[4];
        const bool recovering = fields[1].ends_with(resident_combat_read_suffix);
        std::string_view outcome = recovering ? "native_inventory_layout_reply_unavailable" :
                                                "native_inventory_layout_owner_unavailable";
        const auto body_limit = body.starts_with("stash|") || body.starts_with("pack|") || body.starts_with("bench|")
            ? items::resident_stash_report_limit : 699;
        if (world && sequence && fields[2].size() <= 512 && body.size() <= body_limit &&
            operation.starts_with("op:") && native_scope_id(operation.substr(3)))
        {
            const auto observed = host::observe_ordinary(world, std::nullopt);
            if (observed && observed->phase == session::Phase::hosting && observed->roster &&
                observed->connection && !observed->connection->pawns.empty())
            {
                const auto& roster = *observed->roster;
                auto* stock = observed->connection->pawns.front().save;
                auto* save = guests::find_live(roster, stock, observed->scope, fields[3], fields[2]);
                const auto member = std::ranges::find(roster.guests, fields[2], &session::RosterMember::pawn_name);
                if (save && member != roster.guests.end())
                {
                    const auto receipt = std::ranges::find_if(resident_layout_receipts, [&](const auto& entry) {
                        return entry.world.Get() == world && entry.pawn.Get() == member->pawn &&
                            entry.save.Get() == save && entry.scope == observed->scope && entry.operation == operation;
                    });
                    if (receipt != resident_layout_receipts.end())
                        outcome = receipt->body == body ? receipt->outcome : "native_inventory_layout_operation_conflict";
                    else if (!recovering)
                    {
                        outcome = items::apply_detached_inventory_layout(member->pawn, save, body);
                        if (outcome == "applied" || outcome == "already-applied" || outcome.starts_with("mutation_unverified_"))
                        {
                            if (resident_layout_receipts.size() >= 64) resident_layout_receipts.pop_front();
                            resident_layout_receipts.push_back({world, member->pawn, save, std::string{observed->scope},
                                std::string{operation}, std::string{body}, outcome});
                        }
                    }
                }
            }
        }
        std::string output;
        append_loot_columns(output, {"native-resident-inventory-layout-reply", "1", fields[0], area,
            fields[2], fields[3], operation, outcome});
        publish_reply_frame(ticket, std::make_shared<const std::string>(std::move(output)));
    }

    void dispatch_resident_personal_consumable(std::int64_t ticket, NativeCommand action,
        std::span<const std::string_view> fields, std::string_view status, RC::Unreal::UEngine* engine)
    {
        namespace session = silverfish::session_observation;
        namespace host = silverfish::native_host_resume;
        namespace guests = silverfish::native_host_guest_save;
        namespace consumables = silverfish::native_guest_consumable;
        if (!claim_native_command(ticket, action, fields.size() == 6)) return;
        const bool is_meal = action == NativeCommand::resident_cooked_meal;
        const bool passive = action == NativeCommand::resident_passive_tick;
        const bool recovering = fields[1] == resident_personal_consumable_recover;
        auto sequence = resident_status_sequence(status);
        auto* world = silverfish::native_title_startup::command_world(engine);
        const auto area = session::world_package(world);
        const auto operation = fields[5], body = fields[4];
        const bool container = body.starts_with("kit|");
        const bool mail = body.starts_with("mail|");
        std::string outcome = passive ? "native_passive_tick_owner" :
            is_meal ? "guest_cooked_meal_owner_unavailable" :
            recovering ? "native_personal_consumable_reply_unavailable" : "native_personal_consumable_scope";
        const auto body_limit = container ? resident_container_body_limit :
            passive || is_meal || mail ? std::size_t{768} : consumables::max_personal_use_body;
        if (world && sequence && fields[2].size() <= 512 && body.size() <= body_limit &&
            operation.starts_with("op:") && native_scope_id(operation.substr(3)))
        {
            const auto observed = host::observe_ordinary(world, std::nullopt);
            if (observed && observed->phase == session::Phase::hosting && observed->roster &&
                observed->connection && !observed->connection->pawns.empty())
            {
                const auto& roster = *observed->roster;
                auto* stock = observed->connection->pawns.front().save;
                auto* save = guests::find_live(roster, stock, observed->scope, fields[3], fields[2]);
                const auto member = std::ranges::find(roster.guests, fields[2], &session::RosterMember::pawn_name);
                if (save && member != roster.guests.end())
                {
                    const auto receipt = std::ranges::find_if(resident_consumable_receipts, [&](const auto& entry) {
                        return entry.world.Get() == world && entry.pawn.Get() == member->pawn &&
                            entry.save.Get() == save && entry.scope == observed->scope && entry.operation == operation;
                    });
                    if (receipt != resident_consumable_receipts.end())
                    {
                        outcome = receipt->action == action && receipt->body == body ? receipt->outcome :
                            passive ? "native_passive_tick_conflict" : "native_personal_consumable_operation_conflict";
                        sequence = receipt->sequence;
                    }
                    else if (!recovering)
                    {
                        if (is_meal)
                        {
                            const auto meal = consumables::apply_detached_cooked_meal(member->pawn, save, stock, body);
                            outcome = meal.status == "applied"
                                ? std::format("cooked meal {} {} {} {} {}", meal.food, meal.health, meal.regen, meal.fatigue, meal.intox)
                                : std::string{meal.status};
                        }
                        else if (passive)
                            outcome = silverfish::native_guest_sickness::apply_detached_tick(member->pawn, save, stock, body);
                        else
                        {
                            if (container) outcome = silverfish::native_guest_item::apply_detached_container_use(
                                member->pawn, save, body);
                            else if (mail) outcome = consumables::apply_detached_mail_use(member->pawn, save, stock, body);
                            else outcome = consumables::apply_detached_personal_use(member->pawn, save, stock, body);
                        }
                        if (outcome == "applied" || outcome.starts_with("cooked meal ") || outcome.starts_with("mutation_unverified_"))
                        {
                            if (resident_consumable_receipts.size() >= 64) resident_consumable_receipts.pop_front();
                            resident_consumable_receipts.push_back({world, member->pawn, save, std::string{observed->scope},
                                std::string{operation}, std::string{body}, outcome, sequence, action});
                        }
                    }
                }
            }
        }
        std::string output;
        append_loot_columns(output, {passive ? "native-resident-passive-tick-reply" :
            is_meal ? "native-resident-cooked-meal-reply" : "native-resident-personal-consumable-reply",
            "1", fields[0], area,
            fields[2], fields[3], operation, outcome, std::to_string(sequence)});
        publish_reply_frame(ticket, std::make_shared<const std::string>(std::move(output)));
    }

    std::optional<silverfish::native_guest_item::ShotVector> parse_shot_vector(std::string_view value)
    {
        const auto fields = split_fixed_fields<3>(value, ',');
        if (!fields) return {};
        silverfish::native_guest_item::ShotVector point;
        for (std::size_t index = 0; index < point.size(); ++index)
        {
            const auto component = title_number<double>((*fields)[index]);
            if (!component || !std::isfinite(*component) || std::abs(*component) > 1.0e7) return {};
            point[index] = *component;
        }
        return point;
    }

    struct ResidentGuestSave
    {
        RC::Unreal::UObject *pawn{}, *save{}, *connection{};
        silverfish::native_stock_door::Seat host;
    };

    using ResidentDamageGuests = std::array<death::ResidentGuest, observation::host_roster_limit>;

    std::span<const death::ResidentGuest> resident_damage_guests(ResidentDamageGuests& peers,
        std::span<const silverfish::native_host_guest_save::LiveGuest> live)
    {
        std::ranges::transform(live, peers.begin(), [](const auto& member) {
            return death::ResidentGuest{member.connection, member.controller, member.pawn, member.save, member.character};
        });
        return std::span{peers}.first(live.size());
    }

    death::ResidentHost resident_damage_host(const silverfish::native_host_resume::OrdinaryObservation& host)
    {
        const auto& connection = *host.connection;
        const auto& local = connection.pawns.front();
        return {connection.world, connection.driver, connection.controller, local.actor, local.save,
                host.scope, resident_party_enabled(), resident_friendly_fire_scope == host.scope};
    }

    std::optional<ResidentGuestSave> resident_guest_save(RC::Unreal::UWorld* world,
        std::string_view character, std::string_view pawn, bool player_contact = false)
    {
        namespace session = silverfish::session_observation;
        namespace host = silverfish::native_host_resume;
        namespace guests = silverfish::native_host_guest_save;
        const auto observed = host::observe_ordinary(world, std::nullopt);
        if (!observed || observed->phase != session::Phase::hosting || !observed->roster ||
            !observed->connection || observed->connection->pawns.empty()) return {};
        const auto& roster = *observed->roster;
        const auto& connection = *observed->connection;
        auto* stock = connection.pawns.front().save;
        auto* save = guests::find_live(roster, stock, observed->scope, character, pawn);
        const auto member = std::ranges::find(roster.guests, pawn, &session::RosterMember::pawn_name);
        if (!save || member == roster.guests.end()) return {};
        // A hit can arrive after a guest's save is bound and before the next
        // periodic damage roster update. Use the same admitted roster here.
        if (player_contact && resident_friendly_fire_scope == observed->scope)
        {
            const auto live = guests::live_guests(roster, stock, observed->scope);
            ResidentDamageGuests peers;
            if (live.size() > peers.size() ||
                !death::observe_resident_host(resident_damage_host(*observed), resident_damage_guests(peers, live)))
                return {};
        }
        return ResidentGuestSave{member->pawn, save, member->connection, resident_door_seat(connection, stock)};
    }

    void dispatch_resident_mindcore_carry(std::int64_t ticket, std::span<const std::string_view> fields,
        std::string_view status, RC::Unreal::UEngine* engine)
    {
        namespace mindcore = silverfish::native_mindcore;
        namespace carry = silverfish::native_mindcore_carry;
        namespace save = silverfish::native_save_scope;
        if (!claim_native_command(ticket, NativeCommand::resident_mindcore_carry,
            fields.size() == 12 || fields.size() == 13)) return;
        auto* world = silverfish::native_title_startup::command_world(engine);
        const auto sequence = title_number<std::uint64_t>(fields[8]);
        const auto pitch = title_number<double>(fields[10]), yaw = title_number<double>(fields[11]);
        const auto grip = fields.size() == 13 ? parse_shot_vector(fields[12]) : std::nullopt;
        const auto edge = fields[9] == "grab" ? std::optional{carry::Edge::grab} :
            fields[9] == "hold" ? std::optional{carry::Edge::hold} :
            fields[9] == "release" ? std::optional{carry::Edge::release} : std::nullopt;
        carry::CarryResult result{false, {}, "stock_core_carry_scope_unavailable"};
        std::string row;
        if (world && resident_status_sequence(status) && fields[3] == mindcore::map &&
            native_scope_id(fields[2]) && save::selected_id() == fields[2] && native_scope_id(fields[6]) &&
            sequence && pitch && yaw && edge && ((fields.size() == 13) == grip.has_value()))
            if (const auto guest = resident_guest_save(world, fields[4], fields[5]))
            {
                result = carry::resident_authority(guest->host, guest->pawn, guest->save, fields[7],
                    *sequence, *edge, *pitch, *yaw, grip);
                if (result.accepted) row = carry::resident_authority_row(guest->host);
            }
        std::string reply;
        append_loot_columns(reply, {"native-resident-mindcore-carry-reply", "1", fields[0],
            fields[2], fields[3], fields[4], fields[5], fields[6], fields[7], fields[8], fields[9],
            result.accepted && !row.empty() ? "accepted" : "error", result.reason});
        reply.append(row);
        publish_reply_frame(ticket, std::make_shared<const std::string>(std::move(reply)));
    }

    void dispatch_resident_sealed_package(std::int64_t ticket, std::span<const std::string_view> fields,
        std::string_view status, RC::Unreal::UEngine* engine)
    {
        namespace host = silverfish::native_host_resume;
        namespace guests = silverfish::native_host_guest_save;
        namespace items = silverfish::native_guest_consumable;
        namespace save = silverfish::native_save_scope;
        if (!claim_native_command(ticket, NativeCommand::resident_sealed_package, fields.size() == 10)) return;
        auto* world = silverfish::native_title_startup::command_world(engine);
        const bool recovering = fields[1] == "native-resident-sealed-package-recover";
        items::SealedResult result{"guest_missing_contact_package_refused_scope"};
        std::optional<int> current_wallet;
        struct Receipt
        {
            RC::Unreal::FWeakObjectPtr world, save;
            std::string scope, pawn, character, operation, guid, count, confirmed;
            items::SealedResult result;
        };
        static thread_local std::deque<Receipt> receipts;
        const auto count = title_number<int>(fields[8]);
        if (world && resident_status_sequence(status) && native_scope_id(fields[2]) && native_scope_id(fields[6]) &&
            save::selected_id() == fields[2] && count && (fields[9] == "0" || fields[9] == "1"))
            if (const auto current = host::observe_ordinary(world, std::nullopt);
                current && current->phase == observation::Phase::hosting && current->scope == fields[2] &&
                current->map == fields[3] && current->roster && current->connection && !current->connection->pawns.empty())
            {
                const auto& local = current->connection->pawns.front();
                std::erase_if(receipts, [&](const Receipt& row) {
                    return row.world.Get() != world || row.scope != fields[2];
                });
                const auto matching = std::ranges::find_if(receipts, [&](const Receipt& row) {
                    return row.pawn == fields[4] && row.character == fields[5] && row.operation == fields[6];
                });
                const auto read = [&]() -> items::SealedResult {
                    return matching->guid == fields[7] && matching->count == fields[8] && matching->confirmed == fields[9]
                        ? matching->result : items::SealedResult{"guest_missing_contact_package_refused_operation_conflict"};
                };
                RC::Unreal::UObject *pawn{}, *recipient{};
                if (recovering)
                {
                    // The receipt identified the exact owner before the mutation.
                    // Reading it does not need the old pawn to remain attached.
                    result = matching == receipts.end()
                        ? items::SealedResult{"guest_missing_contact_package_refused_receipt_unavailable"} : read();
                    if (result.status == "used")
                        if (const auto wallet = wallets::Wallet::read_balances(local.save)) current_wallet = wallet->cash;
                }
                else if (fields[5] == "host" && fields[4] == local.name)
                {
                    pawn = local.actor;
                    recipient = local.save;
                }
                else
                {
                    const auto* roster = &*current->roster;
                    const auto member = std::ranges::find(roster->guests, fields[4], &observation::RosterMember::pawn_name);
                    if (member != roster->guests.end())
                    {
                        pawn = member->pawn;
                        recipient = guests::find_live(*roster, local.save, current->scope, fields[5], fields[4]);
                    }
                }
                if (!recovering && pawn && recipient && (fields[5] == "host" || recipient != local.save))
                {
                    if (matching != receipts.end())
                    {
                        if (matching->save.Get() == recipient) result = read();
                    }
                    else
                    {
                        result = items::open_resident_sealed_package(pawn, recipient, local.save, fields[7], *count, fields[9] == "1");
                        if (result.status == "used" || result.status.starts_with("mutation_unverified_"))
                        {
                            if (receipts.size() >= 32) receipts.pop_front();
                            receipts.push_back({world, recipient, std::string{fields[2]}, std::string{fields[4]},
                                std::string{fields[5]}, std::string{fields[6]},
                                std::string{fields[7]}, std::string{fields[8]}, std::string{fields[9]}, result});
                        }
                    }
                }
            }
        std::string reply;
        append_loot_columns(reply, {"native-resident-sealed-package-reply", "1", fields[0], fields[2], fields[3], fields[4],
            fields[5], fields[6], fields[7], fields[8], fields[9], result.status});
        if (result.status == "used")
        {
            append_loot_columns(reply, {"failure", "-7", std::to_string(result.wallet), std::to_string(result.reputation)});
            for (const auto& item : result.awards)
                append_loot_columns(reply, {item.guid, item.class_path, item.text});
            if (current_wallet)
                append_loot_columns(reply, {"current-wallet", std::to_string(*current_wallet)});
        }
        publish_reply_frame(ticket, std::make_shared<const std::string>(std::move(reply)));
    }

    void dispatch_resident_package_handoff(std::int64_t ticket, std::span<const std::string_view> fields,
        std::string_view status, RC::Unreal::UEngine* engine)
    {
        namespace dig = silverfish::native_host_dig;
        namespace host = silverfish::native_host_resume;
        namespace save = silverfish::native_save_scope;
        if (!claim_native_command(ticket, NativeCommand::resident_package_handoff, fields.size() >= 7)) return;
        auto* world = silverfish::native_title_startup::command_world(engine);
        dig::HandoffResult result{"stock_missing_contact_handoff_host_unqualified"};
        if (world && resident_status_sequence(status) && native_scope_id(fields[2]) && save::selected_id() == fields[2])
            if (const auto observed = host::observe_ordinary(world, std::nullopt))
                result = dig::command_handoff(*observed, fields.subspan(2));
        std::string reply;
        append_loot_columns(reply, {"native-resident-package-handoff-reply", "1", fields[0],
            fields[2], fields[3], fields[4], fields[5], fields[6], result.status});
        if (fields[6] == "transfer" && fields.size() == 11)
            append_loot_columns(reply, {fields[7], fields[8], fields[9], fields[10],
                result.class_path, result.text});
        publish_reply_frame(ticket, std::make_shared<const std::string>(std::move(reply)));
    }

    void dispatch_resident_tape_authority(std::int64_t ticket, std::span<const std::string_view> fields,
        std::string_view status, RC::Unreal::UEngine* engine)
    {
        namespace inventory = silverfish::native_authored_pickup;
        namespace mindcore = silverfish::native_mindcore;
        namespace save = silverfish::native_save_scope;
        auto* world = silverfish::native_title_startup::command_world(engine);
        if (!claim_native_command(ticket, NativeCommand::resident_tape_authority, fields.size() == 10)) return;
        const auto area = silverfish::session_observation::world_package(world);
        std::string result{"native_mosby_tape_resident_scope"}, body;
        const auto kind = fields[6], operation = fields[7];
        const auto before = fields[8], after = fields[9];
        if (world && area == fields[3] && resident_status_sequence(status) && native_scope_id(fields[2]) &&
            save::selected_id() == fields[2])
            if (const auto guest = resident_guest_save(world, fields[4], fields[5]))
            {
                if (kind == "mindcore" && after == "-")
                {
                    const auto guid = before == "-" && operation == "preflight"
                        ? inventory::resident_mindcore_results_guid(guest->pawn, guest->save, guest->host.save) : std::string{before};
                    const auto proof = mindcore::resident_tape(guest->host, guest->pawn, guest->save, operation, guid);
                    result = proof.status;
                    if (const auto stage = proof.stage)
                        append_loot_columns(body, {"native-mindcore-tape", area, std::format("native-mindcore-{}", operation),
                            fields[5], guid, proof.status, std::to_string(stage)});
                }
                else if ((operation == "preflight" && after == "-") || (operation == "convert" && after != "-"))
                {
                    const auto proof = inventory::resident_tape(world, guest->pawn, guest->save, guest->host.save, kind, before, after);
                    result = proof.status;
                    std::string_view prefix;
                    if (kind == "stone_maze") prefix = "native-mosby-tape";
                    else if (kind == "eather_pump") prefix = "native-pump-tape";
                    else if (kind == "drill_test_results") prefix = "native-drill-test-results";
                    else if (kind == "drill_instructions") prefix = "native-drill-instructions";
                    if (!prefix.empty() && !proof.station.empty())
                    {
                        body = std::format("{}\t{}-{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t1\t1\t0\t0",
                            prefix, prefix, operation, area, fields[5], proof.station, proof.status,
                            proof.blank.empty() ? "-" : proof.blank, after,
                            proof.step ? std::to_string(*proof.step) : "-", proof.cash, proof.xp);
                        if (proof.stage) body.append("\t").append(std::to_string(*proof.stage));
                        body.push_back('\n');
                    }
                }
            }
        std::string reply;
        append_loot_columns(reply, {"native-resident-tape-authority-reply", "1", fields[0], fields[2],
            area, fields[4], fields[5], kind, operation, before, after, result});
        reply.append(body);
        publish_reply_frame(ticket, std::make_shared<const std::string>(std::move(reply)));
    }

    struct ResidentShotOutcome
    {
        std::string status;
        std::string effect{"-"};
    };

    struct ResidentContactGeometry
    {
        std::string_view actor, bone;
        silverfish::native_guest_item::ShotVector impact, velocity;
        bool guest_defeat{};
        double guest_loss{};
    };

    std::optional<ResidentContactGeometry> parse_resident_contact_geometry(std::string_view body)
    {
        namespace items = silverfish::native_guest_item;
        std::string_view bone;
        bool guest_defeat = false;
        double guest_loss{};
        if (const auto result = split_fixed_fields<5>(body, '|'))
        {
            const auto health = split_fixed_fields<2>(result->back(), ',');
            const auto before = health ? title_number<double>((*health)[0]) : std::nullopt;
            const auto after = health ? title_number<double>((*health)[1]) : std::nullopt;
            if (!before || !after || !(*before > 0 && *before <= 1.0e7 && *after >= -1.0e7 && *after < *before) ||
                (*result)[0].starts_with("player:")) return std::nullopt;
            guest_defeat = *after <= 0.;
            if (!guest_defeat)
            {
                if (!(*result)[0].starts_with("npc:")) return std::nullopt;
                guest_loss = *before - *after;
            }
            body.remove_suffix(result->back().size() + 1);
        }
        if (const auto skeletal = split_fixed_fields<4>(body, '|'))
        {
            bone = skeletal->back();
            body.remove_suffix(bone.size() + 1);
            if ((guest_defeat || guest_loss > 0.) && bone == "-") bone = {};
            else if (!items::valid_resident_projectile_bone(bone)) return std::nullopt;
        }
        const auto fields = split_fixed_fields<3>(body, '|');
        if (!fields || (*fields)[0].empty()) return std::nullopt;
        const auto impact = parse_shot_vector((*fields)[1]), velocity = parse_shot_vector((*fields)[2]);
        if (!impact || !velocity) return std::nullopt;
        return ResidentContactGeometry{(*fields)[0], bone, *impact, *velocity, guest_defeat, guest_loss};
    }

    template <typename Apply>
    ResidentShotOutcome settle_resident_contact_batch(ResidentContactReceipt& batch,
        std::size_t count, bool pellets, Apply apply)
    {
        while (batch.settled_contacts < count)
        {
            constexpr std::string_view missing = "native_weapon_contact_target";
            const bool expired = batch.room_wait && batch.room_wait->index == batch.settled_contacts &&
                batch.room_wait->expires <= BridgeClock::now();
            auto result = expired ? missing : apply(batch.settled_contacts);
            if (result == "native_weapon_contact_owner_unavailable")
                return {"native_weapon_contact_owner_unavailable"};
            if (result == ResidentContactReceipt::pending_room)
            {
                // All contacts in this batch share the original deadline.
                const auto now = BridgeClock::now();
                if (!batch.room_wait)
                    batch.room_wait = ResidentContactReceipt::RoomWait{
                        batch.settled_contacts, now + ResidentContactReceipt::room_timeout};
                if (now < batch.room_wait->expires)
                {
                    batch.room_wait->index = batch.settled_contacts;
                    return {std::string{ResidentContactReceipt::pending_room}};
                }
                result = missing;
            }
            const bool applied = result == "damaged" || result == "defeated" || result == "impacted";
            ++batch.settled_contacts;
            if (!pellets || result.starts_with("mutation_unverified_"))
            {
                batch.status = applied ? "applied" : result;
                batch.effect = applied ? result : "-";
                return {batch.status, batch.effect};
            }
            batch.effect.push_back(result == "damaged" ? 'd' : result == "defeated" ? 'k' : result == "impacted" ? 'i' : 'x');
        }
        batch.status = "applied";
        return {batch.status, batch.effect};
    }

    ResidentShotOutcome settle_resident_contacts(const ResidentGuestSave& guest, ResidentShotReceipt& shot,
        std::int64_t sequence, std::string_view operation, std::string_view body, std::string_view impacts,
        bool recovering)
    {
        namespace items = silverfish::native_guest_item;
        const auto prior = std::ranges::find_if(shot.contacts, [&](const ResidentContactReceipt& entry) {
            return entry.operation == operation || entry.sequence == sequence;
        });
        auto* unfinished = prior == shot.contacts.end() ? nullptr : &*prior;
        if (unfinished)
        {
            if (prior->body != body || prior->operation != operation || prior->sequence != sequence)
                return {"native_weapon_contact_operation_conflict"};
            if (!prior->status.empty()) return {prior->status, prior->effect};
        }
        if (recovering)
        {
            if (unfinished && unfinished->room_wait && unfinished->room_wait->index == unfinished->settled_contacts)
                return {std::string{ResidentContactReceipt::pending_room}};
            return {std::string{combat_receipt_unavailable}};
        }

        if (shot.projectile_count < 1 || shot.projectile_count > items::resident_projectile_limit)
            return {"native_weapon_contact_projectile_count"};
        auto* projectile = RC::Unreal::Cast<RC::Unreal::UClass>(shot.projectile.Get());
        if (!projectile) return {"native_weapon_contact_payload"};

        constexpr std::string_view prop = "!prop|";
        if (impacts.starts_with(prop))
        {
            impacts.remove_prefix(prop.size());
            const auto separator = impacts.find('|');
            if (separator == impacts.npos) return {"native_weapon_contact_prop_fields"};
            const auto ordinal = title_number<unsigned>(impacts.substr(0, separator));
            impacts.remove_prefix(separator + 1);
            const auto next = impacts.find('|');
            if (next == impacts.npos) return {"native_weapon_contact_prop_fields"};
            const auto child = title_number<unsigned>(impacts.substr(0, next));
            if (!ordinal || *ordinal >= static_cast<unsigned>(shot.projectile_count) || !child ||
                *child >= silverfish::native_guest_primary_input::projectile_prop_limit)
                return {"native_weapon_contact_prop_fields"};
            auto& known = shot.prop_ordinals[*ordinal];
            const auto bit = static_cast<std::uint8_t>(1u << *child);
            if (known & bit) return {"native_weapon_contact_operation_conflict"};
            known |= bit;
            const auto reference = silverfish::native_anomaly_fields::settle_projectile_prop(guest.host.world,
                guest.pawn, projectile, silverfish::native_save_scope::selected_id(), impacts.substr(next + 1));
            const ResidentShotOutcome outcome = reference
                ? ResidentShotOutcome{"applied", std::format("prop:{}", reference)}
                : ResidentShotOutcome{"native_weapon_contact_prop_unavailable"};
            shot.contacts.push_back({std::string{operation}, std::string{body}, outcome.status, outcome.effect, sequence});
            return outcome;
        }

        constexpr std::string_view detonation = "!blast|";
        if (impacts.starts_with(detonation))
        {
            impacts.remove_prefix(detonation.size());
            const auto divider = impacts.find('|');
            if (divider == impacts.npos) return {"native_weapon_contact_payload"};
            const auto ordinal = title_number<unsigned>(impacts.substr(0, divider));
            if (!ordinal || *ordinal >= static_cast<unsigned>(shot.projectile_count))
                return {"native_weapon_contact_projectile_count"};
            const auto bit = std::uint32_t{1} << *ordinal;
            if (shot.detonation_ordinals & bit) return {"native_weapon_contact_operation_conflict"};

            // Claim before entering the engine. The original blast can trigger
            // other stock callbacks before this command returns.
            shot.detonation_ordinals |= bit;
            const auto result = silverfish::native_anomaly_fields::settle_projectile_detonation(
                guest.host.world, guest.pawn, projectile, impacts.substr(divider + 1));
            const ResidentShotOutcome outcome = result == "detonated"
                ? ResidentShotOutcome{"applied", "detonated"} : ResidentShotOutcome{std::string{result}};
            shot.contacts.push_back({std::string{operation}, std::string{body}, outcome.status, outcome.effect, sequence});
            return outcome;
        }

        const bool pellets = impacts.starts_with('#');
        if (pellets != (shot.projectile_count > 1)) return {"native_weapon_contact_projectile_count"};
        std::array<ResidentContactGeometry, items::resident_projectile_limit> contacts;
        std::size_t count{};
        std::uint32_t ordinals{};
        do
        {
            const auto separator = pellets ? impacts.find(';') : std::string_view::npos;
            auto row = impacts.substr(0, separator);
            if (separator == std::string_view::npos) impacts = {};
            else if (separator + 1 == impacts.size()) return {"native_weapon_contact_payload"};
            else impacts.remove_prefix(separator + 1);

            unsigned ordinal{};
            if (pellets)
            {
                const auto marker = row.find('|');
                if (marker < 2 || marker > 3 || row[0] != '#' || (marker == 3 && row[1] == '0'))
                    return {"native_weapon_contact_payload"};
                const auto index = title_number<unsigned>(row.substr(1, marker - 1));
                if (!index || *index >= static_cast<unsigned>(shot.projectile_count))
                    return {"native_weapon_contact_payload"};
                ordinal = *index;
                row.remove_prefix(marker + 1);
            }
            const auto bit = std::uint32_t{1} << ordinal;
            if ((ordinals & bit) || count >= contacts.size()) return {"native_weapon_contact_payload"};
            if (!unfinished && (shot.contact_ordinals & bit)) return {"native_weapon_contact_operation_conflict"};
            const auto contact = parse_resident_contact_geometry(row);
            if (!contact) return {"native_weapon_contact_payload"};
            ordinals |= bit;
            contacts[count++] = *contact;
        } while (!impacts.empty());

        // Reserve the ordinals before calling the stock damage graph. If the
        // exact owner disappears, only this report may resume its remaining hits.
        if (!unfinished)
        {
            shot.contact_ordinals |= ordinals;
            unfinished = &shot.contacts.emplace_back(ResidentContactReceipt{
                std::string{operation}, std::string{body}, {}, pellets ? "pellets:" : "-", sequence});
        }
        return settle_resident_contact_batch(*unfinished, count, pellets, [&](std::size_t index) {
            const auto& contact = contacts[index];
            return items::apply_detached_shot_contact(guest.pawn, guest.save, projectile,
                contact.actor, contact.impact, contact.velocity, contact.bone, contact.guest_defeat, contact.guest_loss);
        });
    }

    std::optional<std::size_t> read_reload_credits(std::string_view text,
        std::span<silverfish::native_guest_item::ReloadAmmoCredit> credits)
    {
        if (text == "-") return 0;
        for (std::size_t index = 0; index < credits.size(); ++index)
        {
            const auto separator = text.find(';');
            const auto row = split_fixed_fields<4>(text.substr(0, separator), ',');
            if (!row || (*row)[0].size() != 32) return {};
            const auto before = title_number<int>((*row)[1]), after = title_number<int>((*row)[2]);
            const auto data = (*row)[3];
            if (!before || !after || *before < 0 || *after <= *before || (*before == 0) == (data == "-"))
                return {};
            credits[index] = {(*row)[0], *before, *after, data == "-" ? std::string_view{} : data};
            if (separator == text.npos) return index + 1;
            text.remove_prefix(separator + 1);
        }
        return {};
    }

    ResidentShotOutcome settle_resident_shot(const ResidentGuestSave& guest, NativeCommand action, std::string_view visit,
        std::int64_t sequence, std::string_view operation, std::string_view body, bool recovering)
    {
        namespace items = silverfish::native_guest_item;
        const bool contact = action == NativeCommand::resident_weapon_contact;
        const bool reloading = action == NativeCommand::resident_weapon_reload_result;
        const auto first = body.find('|');
        const auto second = first == std::string_view::npos ? std::string_view::npos : body.find('|', first + 1);
        if (second == std::string_view::npos) return {"native_weapon_shot_payload"};
        const auto keyed = action == NativeCommand::resident_weapon_shot ? split_fixed_fields<4>(body, '|') : std::nullopt;
        const auto shot_body = keyed ? body.substr(0, body.rfind('|')) : body;
        const auto shot = action == NativeCommand::resident_weapon_shot ? split_fixed_fields<3>(shot_body, '|') : std::nullopt;
        const auto reload = reloading ? split_fixed_fields<7>(body, '|') : std::nullopt;
        const auto switched = reloading && !reload ? split_fixed_fields<10>(body, '|') : std::nullopt;
        if (!contact && !shot && !reload && !switched) return {"native_weapon_shot_payload"};
        const auto firing = contact ? unsigned_field(body.substr(0, first)) : std::optional{sequence};
        const auto guid = contact ? body.substr(first + 1, second - first - 1) : body.substr(0, first);
        if (!firing || *firing <= 0 || (contact && *firing >= sequence)) return {"native_weapon_shot_sequence"};
        const auto owner = [&](const ResidentGuestShots& entry) {
            return entry.world.Get() == guest.host.world && entry.pawn.Get() == guest.pawn &&
                entry.save.Get() == guest.save && entry.visit == visit;
        };
        const auto history = std::ranges::find_if(resident_guest_shots, owner);
        ResidentShotReceipt* found{};
        if (history != resident_guest_shots.end())
        {
            auto& receipts = history->receipts;
            const auto match = std::ranges::lower_bound(receipts, *firing, {}, &ResidentShotReceipt::sequence);
            if (match != receipts.end() && match->sequence == *firing)
                found = &*match;
        }
        if (contact)
        {
            if (!found || found->action != NativeCommand::resident_weapon_shot ||
                found->shot_status != "applied" || found->guid != guid)
                return {recovering ? std::string{combat_receipt_unavailable} : "native_weapon_contact_shot_unavailable"};
            return settle_resident_contacts(guest, *found, sequence, operation, body, body.substr(second + 1), recovering);
        }

        if (found)
            return found->action == action && found->operation == operation && found->body == body
                ? ResidentShotOutcome{found->shot_status} : ResidentShotOutcome{"native_weapon_shot_operation_conflict"};
        if (recovering) return {std::string{combat_receipt_unavailable}};
        if (history != resident_guest_shots.end() && history->receipts.back().sequence > sequence)
            return {"native_weapon_shot_sequence"};
        std::string_view status;
        RC::Unreal::UClass* projectile{};
        int projectile_count{}, loaded{};
        if (reloading)
        {
            const auto fields = reload ? std::span<const std::string_view>{*reload}
                                       : std::span<const std::string_view>{*switched};
            const auto before = title_number<int>(fields[2]), after = title_number<int>(fields[3]);
            const auto reserve_before = title_number<int>(fields[4]), reserve_after = title_number<int>(fields[5]);
            const auto previous = switched ? title_number<int>(fields[8]) : std::optional{0};
            std::array<items::ReloadAmmoDebit, 64> stacks;
            std::array<items::ReloadAmmoCredit, 64> returned;
            const auto count = switched && fields[6] == "-" ? std::optional<std::size_t>{0}
                                                           : read_reload_debits(fields[6], stacks);
            const auto credits = switched ? read_reload_credits(fields[9], returned) : std::optional<std::size_t>{0};
            if (!before || !after || !reserve_before || !reserve_after || !count || !previous || !credits)
                return {"native_weapon_reload_payload"};
            status = items::apply_detached_reload(guest.pawn, guest.save, {guid, fields[1], *before, *after,
                *reserve_before, *reserve_after, std::span{stacks.data(), *count},
                switched ? fields[7] : std::string_view{}, *previous, std::span{returned.data(), *credits}});
            loaded = *after;
        }
        else
        {
            const auto before = title_number<int>((*shot)[1]), after = title_number<int>((*shot)[2]);
            if (!before || !after || *after < 0 || *before <= 0 || *before > 32768 || *after != *before - 1)
                return {"native_weapon_shot_payload"};
            const auto round_id = keyed ? title_number<int>((*keyed)[3]) : std::optional{0};
            if (!round_id || (keyed && *round_id <= 0)) return {"native_weapon_shot_payload"};
            auto result = items::debit_detached_shot(guest.pawn, guest.save, guid, *before, *after);
            // An absent guest row cannot be debited. Retain a contact receipt
            // for the actual fired round without touching an unrelated item.
            if (keyed && !result.accepted && (result.status == "native_weapon_shot_item_unavailable" ||
                result.status == "native_weapon_shot_round_unavailable" ||
                result.status == "native_weapon_shot_receiver_unavailable"))
            {
                const auto reported = items::reported_direct_round(*round_id, *before, *after);
                if (reported.accepted) result = reported;
            }
            status = result.accepted ? "applied" : result.status;
            projectile = result.projectile;
            projectile_count = result.projectile_count;
            loaded = result.after;
        }
        const std::string outcome{status};
        if (status == "applied" || status.starts_with("mutation_unverified_"))
        {
            // Another guest's firing or reloads must not evict a round that is still in flight.
            if (history == resident_guest_shots.end())
            {
                if (resident_guest_shots.size() >= silverfish::session_observation::host_roster_limit)
                    resident_guest_shots.pop_front();
                resident_guest_shots.push_back({guest.host.world, guest.pawn, guest.save, std::string{visit}, {}});
            }
            else
                resident_guest_shots.splice(resident_guest_shots.end(), resident_guest_shots, history);

            auto& receipts = resident_guest_shots.back().receipts;
            if (receipts.size() >= resident_shots_per_guest) receipts.pop_front();
            receipts.push_back(ResidentShotReceipt{projectile, std::string{guid}, std::string{operation},
                std::string{body}, sequence, action, outcome, projectile_count});
        }
        if (status == "applied")
        {
            if (const auto held = std::ranges::find_if(resident_held, [&](const auto& entry) {
                    return entry.world.Get() == guest.host.world && entry.pawn.Get() == guest.pawn &&
                        entry.save.Get() == guest.save && entry.guid == guid;
                }); held != resident_held.end()) held->rounds = loaded;
        }
        return {outcome};
    }

    void dispatch_resident_weapon_shot(std::int64_t ticket, NativeCommand action,
        std::span<const std::string_view> fields, std::string_view status, RC::Unreal::UEngine* engine)
    {
        if (!claim_native_command(ticket, action, fields.size() == 8)) return;
        const bool contact = action == NativeCommand::resident_weapon_contact;
        const auto sequence = unsigned_field(fields[5]);
        const auto operation = fields[7], body = fields[6];
        auto* world = silverfish::native_title_startup::command_world(engine);
        const auto area = silverfish::session_observation::world_package(world);
        const bool recovering = fields[1].ends_with(resident_combat_read_suffix);
        ResidentShotOutcome outcome{recovering ? std::string{combat_receipt_unavailable} : "native_weapon_shot_owner_unavailable"};
        const auto limit = action == NativeCommand::resident_weapon_reload_result
            ? silverfish::native_guest_item::resident_reload_body_limit
            : contact ? silverfish::native_guest_item::resident_contact_body_limit : 640;
        if (world && resident_status_sequence(status) && fields[2].size() <= 512 && body.size() <= limit &&
            native_scope_id(fields[4]) && sequence && *sequence > 0 && *sequence < (1ll << 53) &&
            operation.starts_with("op:") && native_scope_id(operation.substr(3)))
        {
            const bool player_contact = contact && !recovering && body.find("|player:") != body.npos;
            if (const auto guest = resident_guest_save(world, fields[3], fields[2], player_contact))
                outcome = settle_resident_shot(*guest, action, fields[4], *sequence, operation, body, recovering);
        }
        std::string output;
        const auto tag = action == NativeCommand::resident_weapon_reload_result ? "native-resident-weapon-reload-result-reply" :
            contact ? "native-resident-weapon-contact-reply" : "native-resident-weapon-shot-reply";
        append_loot_columns(output, {tag,
            "1", fields[0], area, fields[2], fields[3], fields[4], fields[5], operation, outcome.status, outcome.effect});
        publish_reply_frame(ticket, std::make_shared<const std::string>(std::move(output)));
    }

    void publish_power_reply(std::int64_t ticket, std::span<const std::string_view> fields,
        std::string_view phase, std::string_view area, std::int64_t sequence, std::string_view pawn,
        std::string_view error, std::string rows, bool replayed = false)
    {
        std::string output;
        append_loot_columns(output, {"native-resident-stock-switch-reply", "1", fields[0], phase, area,
            std::to_string(sequence), pawn, error.empty() ? (replayed ? "replayed" : "accepted") : "error", error});
        output.append(rows);
        publish_reply_frame(ticket, std::make_shared<const std::string>(std::move(output)));
    }

    void dispatch_projectile_prop_ack(std::int64_t ticket, std::span<const std::string_view> fields,
        RC::Unreal::UEngine* engine)
    {
        if (!claim_native_command(ticket, NativeCommand::resident_weapon_prop_ack, fields.size() == 6)) return;
        auto* world = silverfish::native_title_startup::command_world(engine);
        const auto sequence = title_number<std::uint64_t>(fields[4]);
        const auto reference = title_number<unsigned>(fields[5]);
        const bool accepted = sequence && reference && silverfish::native_guest_primary_input::acknowledge_projectile_prop(
            world, fields[2], fields[3], *sequence, *reference);
        std::string output;
        append_loot_columns(output, {"native-resident-weapon-prop-ack-reply", "1", fields[0], fields[2],
            fields[3], fields[4], fields[5], accepted ? "accepted" : "error"});
        publish_reply_frame(ticket, std::make_shared<const std::string>(std::move(output)));
    }

    std::optional<melee::MeleeContact> parse_resident_melee_contact(std::string_view text)
    {
        const auto parts = split_fixed_fields<22>(text, ';');
        if (!parts || ((*parts)[9] != "0" && (*parts)[9] != "1")) return {};
        const auto bone = parts->back();
        if (bone != "-" && (bone.empty() || !melee::valid_contact_bone(bone))) return {};
        melee::MeleeContact hit{std::string{(*parts)[0]}, std::string{(*parts)[1]}};
        std::size_t index = 2;
        const auto parse = [&](double& value) {
            const auto projected = title_number<double>((*parts)[index++]);
            if (!projected || !std::isfinite(*projected)) return false;
            value = *projected;
            return true;
        };
        if (!std::ranges::all_of(hit.offset, parse) || !std::ranges::all_of(hit.direction, parse) ||
            !parse(hit.knockback)) return {};
        hit.breach = (*parts)[index++] == "1";
        if (!std::ranges::all_of(hit.damage, parse)) return {};
        hit.bone.emplace(bone == "-" ? std::string_view{} : bone);
        return hit;
    }

    ResidentShotOutcome settle_resident_melee(const ResidentGuestSave& guest, std::string_view visit,
        std::int64_t sequence, std::string_view operation, std::string_view body, bool recovering)
    {
        constexpr auto pending_room = ResidentContactReceipt::pending_room;
        const auto owned = [&](const ResidentMeleeReceipt& receipt) {
            return receipt.world.Get() == guest.host.world && receipt.pawn.Get() == guest.pawn &&
                receipt.save.Get() == guest.save && receipt.visit == visit;
        };
        auto& receipts = resident_melee_receipts;
        const auto prior = std::ranges::find_if(receipts, [&](const auto& receipt) {
                return owned(receipt) && (receipt.sequence == sequence || receipt.operation == operation);
            });
        if (prior != receipts.end())
        {
            if (prior->sequence != sequence || prior->operation != operation || prior->body != body)
                return {"native_melee_contact_operation_conflict"};
            if (prior->status == pending_room && BridgeClock::now() >= prior->room_expires)
                prior->status = "reported_contact_target";
            if (prior->status != pending_room || recovering)
                return {std::string{prior->status}, std::string{prior->effect}};
        }
        if (recovering) return {std::string{combat_receipt_unavailable}};
        if (std::ranges::any_of(receipts, [&](const auto& receipt) {
                return owned(receipt) && receipt.sequence > sequence;
            })) return {"native_melee_contact_sequence_expired"};
        const auto fields = split_fixed_fields<2>(body, '|');
        if (!fields) return {"native_melee_contact_payload"};
        const auto hit = parse_resident_melee_contact((*fields)[1]);
        if (!hit) return {"native_melee_contact_payload"};
        const auto result = melee::apply_ordinary_contact(guest.pawn, guest.save, guest.host.save, (*fields)[0], *hit);
        const auto status = result.applied ? std::string_view{"applied"} : result.status;
        const auto effect = result.applied ? (result.lethal ? "defeated" : "hit") : "-";
        if (prior != receipts.end())
        {
            prior->status = status;
            prior->effect = effect;
        }
        else if (result.applied || status == pending_room || status.starts_with("mutation_unverified_"))
        {
            if (receipts.size() >= 192) receipts.pop_front();
            const auto expires = status == pending_room ? BridgeClock::now() + ResidentContactReceipt::room_timeout
                                                        : BridgeClock::time_point{};
            receipts.push_back({guest.host.world, guest.pawn, guest.save, std::string{visit}, std::string{operation},
                std::string{body}, sequence, status, effect, expires});
        }
        return {std::string{status}, effect};
    }

    void dispatch_resident_melee(std::int64_t ticket, std::span<const std::string_view> fields,
        std::string_view status, RC::Unreal::UEngine* engine)
    {
        if (!claim_native_command(ticket, NativeCommand::resident_melee_contact, fields.size() == 8)) return;
        const auto sequence = unsigned_field(fields[5]);
        const auto operation = fields[7], body = fields[6];
        auto* world = silverfish::native_title_startup::command_world(engine);
        const auto area = observation::world_package(world);
        const bool recovering = fields[1].ends_with(resident_combat_read_suffix);
        ResidentShotOutcome outcome{recovering ? std::string{combat_receipt_unavailable} : "native_melee_contact_owner_unavailable"};
        if (world && resident_status_sequence(status) && fields[2].size() <= 512 && body.size() <= resident_melee_body_limit &&
            native_scope_id(fields[4]) && sequence && *sequence > 0 && *sequence < (1ll << 53) &&
            operation.starts_with("op:") && native_scope_id(operation.substr(3)))
        {
            const bool player_contact = !recovering && body.find("|player:") != body.npos;
            if (const auto guest = resident_guest_save(world, fields[3], fields[2], player_contact))
                outcome = settle_resident_melee(*guest, fields[4], *sequence, operation, body, recovering);
        }
        std::string output;
        append_loot_columns(output, {"native-resident-melee-contact-reply", "1", fields[0], area,
            fields[2], fields[3], fields[4], fields[5], operation, outcome.status, outcome.effect});
        publish_reply_frame(ticket, std::make_shared<const std::string>(std::move(output)));
    }

    std::string_view settle_resident_dig(const ResidentGuestSave& guest, std::string_view visit,
        std::int64_t sequence, std::string_view operation, std::string_view body, bool recovering)
    {
        const auto owned = [&](const ResidentMeleeReceipt& receipt) {
            return receipt.world.Get() == guest.host.world && receipt.pawn.Get() == guest.pawn &&
                receipt.save.Get() == guest.save && receipt.visit == visit;
        };
        auto& receipts = resident_dig_receipts;
        if (const auto prior = std::ranges::find_if(receipts, [&](const auto& receipt) {
                return owned(receipt) && (receipt.sequence == sequence || receipt.operation == operation);
            }); prior != receipts.end())
        {
            return prior->sequence == sequence && prior->operation == operation && prior->body == body
                ? prior->status : "stock_guest_dig_operation_conflict";
        }
        if (recovering) return combat_receipt_unavailable;
        if (std::ranges::any_of(receipts, [&](const auto& receipt) { return owned(receipt) && receipt.sequence > sequence; }))
            return "stock_guest_dig_sequence_expired";
        const auto fields = split_fixed_fields<2>(body, '|');
        const auto contact = fields ? split_fixed_fields<3>((*fields)[1], ':') : std::nullopt;
        if (!contact || (*contact)[0] != "contact") return "stock_guest_dig_contact_unqualified";
        const auto axes = split_fixed_fields<6>((*contact)[1], ',');
        if (!axes) return "stock_guest_dig_contact_unqualified";
        silverfish::native_host_dig::GuestContact ground;
        for (std::size_t index = 0; index < ground.point.size(); ++index)
        {
            const auto point = title_number<double>((*axes)[index]);
            const auto normal = title_number<double>((*axes)[index + 3]);
            if (!point || !normal) return "stock_guest_dig_contact_unqualified";
            ground.point[index] = *point;
            ground.normal[index] = *normal;
        }
        ground.material = (*contact)[2];
        const auto settled = silverfish::native_host_dig::apply_resident_dig(guest.pawn, guest.save, (*fields)[0], ground);
        const auto status = settled.accepted ? std::string_view{"applied"} : settled.status;
        if (settled.accepted || status.starts_with("mutation_unverified_"))
        {
            if (receipts.size() >= 192) receipts.pop_front();
            receipts.push_back({guest.host.world, guest.pawn, guest.save, std::string{visit}, std::string{operation},
                std::string{body}, sequence, status, "-"});
        }
        return status;
    }

    void dispatch_resident_dig(std::int64_t ticket, std::span<const std::string_view> fields,
        std::string_view status, RC::Unreal::UEngine* engine)
    {
        if (!claim_native_command(ticket, NativeCommand::resident_dig_contact, fields.size() == 8)) return;
        const auto sequence = unsigned_field(fields[5]);
        const auto operation = fields[7], body = fields[6];
        auto* world = silverfish::native_title_startup::command_world(engine);
        const auto area = observation::world_package(world);
        const bool recovering = fields[1].ends_with(resident_combat_read_suffix);
        std::string_view outcome = recovering ? combat_receipt_unavailable : "stock_guest_dig_owner_unqualified";
        if (world && resident_status_sequence(status) && fields[2].size() <= 512 && body.size() <= 640 &&
            native_scope_id(fields[4]) && sequence && *sequence > 0 && *sequence < (1ll << 53) &&
            operation.starts_with("op:") && native_scope_id(operation.substr(3)))
        {
            if (const auto guest = resident_guest_save(world, fields[3], fields[2]))
                outcome = settle_resident_dig(*guest, fields[4], *sequence, operation, body, recovering);
        }
        std::string output;
        append_loot_columns(output, {"native-resident-dig-contact-reply", "1", fields[0], area,
            fields[2], fields[3], fields[4], fields[5], operation, outcome, "-"});
        publish_reply_frame(ticket, std::make_shared<const std::string>(std::move(output)));
    }

    void dispatch_resident_power_report(std::int64_t ticket, std::span<const std::string_view> fields,
        std::string_view status, RC::Unreal::UEngine* engine)
    {
        if (!claim_native_command(ticket, NativeCommand::resident_power_report, fields.size() == resident_power_report_fields)) return;
        const auto sequence = resident_status_sequence(status);
        auto* world = silverfish::native_title_startup::command_world(engine);
        const auto area = silverfish::session_observation::world_package(world);
        const auto name = fields[4], operation = fields[6];
        std::string local, rows;
        bool replayed = false;
        std::string_view error = "stock_switch_scope_unavailable";
        if (world && sequence && fields[7] == area && fields[2].size() <= 512 && name.size() <= 384 &&
            native_scope_id(operation) && (fields[5] == "0" || fields[5] == "1"))
        {
            const auto guest = resident_guest_save(world, fields[3], fields[2]);
            if (guest && guest->connection && door::qualified_guest(guest->host, guest->pawn, guest->save))
            {
                local = RC::to_utf8_string(guest->host.pawn->GetFullName());
                const bool desired = fields[5] == "1";
                auto prior = std::ranges::find_if(resident_power_receipts, [&](const auto& receipt) {
                    return receipt.operation == operation && receipt.world.Get() == world &&
                        receipt.driver.Get() == guest->host.driver && receipt.connection.Get() == guest->connection &&
                        receipt.pawn.Get() == guest->pawn && receipt.save.Get() == guest->save;
                });
                replayed = prior != resident_power_receipts.end();
                const auto version = static_cast<std::uint64_t>(sequence) + 1;
                if (!replayed && pending_latches && std::ranges::any_of(resident_power_receipts, [&](const auto& row) {
                    return row.latch_deadline > BridgeClock::now() && row.world.Get() == world && row.actor == name;
                }))
                {
                    // A separate press on this connected latch must wait for its knob to finish.
                    publish_power_reply(ticket, fields, "hosting", area, sequence, local, "stock_switch_latch_pending", {});
                    return;
                }
                if (!replayed)
                {
                    ResidentPowerReceipt receipt{world, guest->host.driver, guest->connection,
                        guest->pawn, guest->save, std::string{operation}, std::string{name}, desired};
                    const auto retained = std::ranges::find(resident_retained_power, name, &ResidentPower::actor);
                    const auto path = name.substr(name.find(' ') + 1);
                    const auto package = path.substr(0, path.find('.'));
                    if (retained != resident_retained_power.end() && retained->state &&
                        retained->state->lamp < power::LampCondition::broken && package != area &&
                        !silverfish::native_zone::streamed_level_visible(world, package))
                    {
                        // Retain the result for the exact device until the host level is visible.
                        auto row = std::move(*retained);
                        if (row.state->powered != desired)
                        {
                            row.state->powered = desired;
                            row.state->media.clear();
                            row.state->media_origin_ms = 0;
                            row.version = std::max(version, row.version + 1);
                        }
                        receipt.state = row.state;
                        receipt.version = row.version;
                        receipt.error.clear();
                        resident_retained_power.erase(retained);
                        resident_retained_power.push_back(std::move(row));
                    }
                    else if (resident_power.size() < resident_power_limit ||
                        std::ranges::find(resident_power, name, &ResidentPower::actor) != resident_power.end())
                    {
                        const auto result = power::dispatch(guest->host, guest->pawn, guest->save, name, desired);
                        if (result.pending_latch)
                        {
                            pending_latches = true;
                            receipt.latch = result.pending_latch;
                            receipt.door = result.pending_door;
                            receipt.latch_deadline = BridgeClock::now() + std::chrono::seconds{2};
                        }
                        record_power_result(receipt, result, version);
                    }
                    if (resident_power_receipts.size() == 256) resident_power_receipts.pop_front();
                    resident_power_receipts.push_back(std::move(receipt));
                    prior = std::prev(resident_power_receipts.end());
                }
                if (prior->actor == name && prior->powered == desired)
                {
                    // Re-read on the game thread if the retry beats the next host scan.
                    if (replayed && prior->latch_deadline != BridgeClock::time_point{})
                    {
                        settle_pending_latches(guest->host, version);
                        replayed = false;
                    }
                    // A lost reply can be retried after another player has used the device.
                    // Return the original observation and keep the newer world state in place.
                    if (prior->state) append_power_state(rows, area, name, *prior->state, prior->version);
                    error = prior->error;
                }
                else error = "operation_id_conflict";
            }
        }
        publish_power_reply(ticket, fields, "hosting", area, sequence, local, error, std::move(rows), replayed);
    }

    std::optional<power::State> parse_power_state(std::string_view powered, std::string_view condition)
    {
        if (powered != "0" && powered != "1") return {};
        if (condition == "-") return power::State{powered == "1"};
        if (powered == "1" && condition.starts_with("media=") && power::media_filename(condition.substr(6)))
            return power::State{true, power::LampCondition::none, std::string{condition.substr(6)}};
        if (condition == "intact") return power::State{powered == "1", power::LampCondition::intact};
        if (powered == "0" && condition == "broken") return power::State{false, power::LampCondition::broken};
        if (powered == "0" && condition == "removed") return power::State{false, power::LampCondition::removed};
        return {};
    }

    void dispatch_resident_power_project(std::int64_t ticket, NativeCommand action,
        std::span<const std::string_view> fields, std::string_view status, RC::Unreal::UEngine* engine)
    {
        namespace session = silverfish::session_observation;
        const bool release = action == NativeCommand::resident_power_release;
        const bool count_ok = release ? fields.size() == 5 :
            fields.size() >= 6 && fields.size() <= 5 + resident_power_project_limit;
        if (!claim_native_command(ticket, action, count_ok)) return;
        const auto sequence = resident_status_sequence(status);
        auto* world = silverfish::native_title_startup::command_world(engine);
        const auto area = session::world_package(world);
        const auto requested_area = fields[release ? 3 : 2];
        const auto acknowledgement = fields[4] == "-" ? std::optional<std::int64_t>{0} : unsigned_field(fields[4]);
        std::string local, rows;
        std::string_view error = "stock_switch_scope_unavailable";
        if (world && sequence && area == requested_area && acknowledgement)
        {
            if (const auto connection = session::observe(world, session::Seat::guest, area, false))
            {
                if (const auto visit = silverfish::native_guest_join::ordinary_visit(*connection))
                {
                    auto* pawn = connection->pawns.front().actor;
                    local = connection->pawns.front().name;
                    const auto seat = resident_door_seat(*connection, visit->save);
                    const auto match = release ? std::nullopt : split_fixed_fields<4>(fields[3], '@');
                    if (release)
                    {
                        const auto cache = std::ranges::find(resident_power, fields[2], &ResidentPower::actor);
                        if (cache != resident_power.end() && cache->pending == static_cast<std::uint64_t>(*acknowledgement))
                            release_power_preview(cache->pending);
                        error = {};
                    }
                    else if (match && (*match)[0] == visit->session && (*match)[1] == visit->visit &&
                        (*match)[2] == visit->scope && (*match)[3] == local && pawn == seat.pawn &&
                        (*acknowledgement == 0 || fields.size() == 6))
                    {
                        error = {};
                        const auto now = BridgeClock::now();
                        for (auto entry : fields.subspan(5))
                        {
                            const auto timed = split_fixed_fields<5>(entry, '|');
                            const auto row = timed
                                ? std::optional{std::array{(*timed)[0], (*timed)[1], (*timed)[2], (*timed)[3]}}
                                : split_fixed_fields<4>(entry, '|');
                            if (!row || (*row)[0].size() > 384) continue;
                            const auto version = unsigned_field((*row)[3]);
                            if (!version || *version <= 0) continue;
                            if ((*row)[2] == "absent")
                            {
                                if (timed || *acknowledgement || (*row)[1] != "0") continue;
                                const auto cache = std::ranges::find(resident_power, (*row)[0], &ResidentPower::actor);
                                if (cache != resident_power.end())
                                {
                                    if (cache->version == 0 || cache->version > static_cast<std::uint64_t>(*version) ||
                                        (cache->pending && cache->expires > now) ||
                                        !power::retire_presentation(seat, cache->actor)) continue;
                                    resident_power.erase(cache);
                                }
                                rows.append("native-stock-switch-absent\t").append(area).push_back('\t');
                                append_status_field(rows, (*row)[0]);
                                rows.push_back('\n');
                                continue;
                            }
                            auto expected = parse_power_state((*row)[1], (*row)[2]);
                            if (!expected) continue;
                            std::optional<std::uint64_t> position_ms;
                            if (timed)
                            {
                                const auto clock = split_fixed_fields<2>((*timed)[4], ':');
                                if (!clock || expected->media.empty()) continue;
                                const auto origin = unsigned_field((*clock)[0]);
                                const auto position = unsigned_field((*clock)[1]);
                                if (!origin || *origin <= 0 || *origin >= (1LL << 53) ||
                                    ((*clock)[1] != "-" && (!position || *position < 0 ||
                                        *position > static_cast<std::int64_t>(power::max_media_position_ms)))) continue;
                                expected->media_origin_ms = static_cast<std::uint64_t>(*origin);
                                if (position) position_ms = static_cast<std::uint64_t>(*position);
                            }
                            ResidentPower* cache{};
                            const auto projected = power::apply(seat, (*row)[0], *expected, *version, position_ms,
                                [&](RC::Unreal::UObject* streamed) -> std::optional<bool> {
                                    cache = track_resident_power((*row)[0], streamed);
                                    if (!cache) return {};
                                    if (cache->pending && cache->pending == static_cast<std::uint64_t>(*acknowledgement))
                                        release_power_preview(cache->pending);
                                    else if (cache->pending && (cache->expires <= now ||
                                        expected->lamp == power::LampCondition::broken || expected->lamp == power::LampCondition::removed))
                                        cache->pending = 0;
                                    if (cache->pending || cache->version > static_cast<std::uint64_t>(*version)) return {};
                                    // A first observation or a reloaded occurrence restores the door silently.
                                    return cache->state.has_value();
                                });
                            if (projected == power::Projection::unavailable)
                            {
                                rows.append("native-stock-switch-unavailable\t").append(area).push_back('\t');
                                append_status_field(rows, (*row)[0]);
                                rows.push_back('\n');
                            }
                            if (projected != power::Projection::applied) continue;
                            cache->state = expected;
                            cache->version = *version;
                            append_power_state(rows, area, cache->actor, *expected, cache->version);
                        }
                    }
                }
            }
        }
        publish_power_reply(ticket, fields, "connected", area, sequence, local, error, std::move(rows));
    }

    void dispatch_resident_world_roster(std::int64_t ticket, NativeCommand action, std::span<const std::string_view> fields,
        std::string_view status, RC::Unreal::UEngine* engine, const std::shared_ptr<const std::string>& body)
    {
        namespace session = silverfish::session_observation;
        namespace joins = silverfish::native_guest_join;
        if (!claim_native_command(ticket, action, fields.size() == 8)) return;
        const bool acid = action == NativeCommand::resident_acid_project;
        const bool fixed = action == NativeCommand::resident_fixed_project;
        const bool ground_fire = action == NativeCommand::resident_drum_fire_project;
        const bool canisters = action == NativeCommand::resident_mobile_canisters_project;
        const bool explosion = action == NativeCommand::resident_stock_explosion_play;
        const bool electrodes = action == NativeCommand::resident_electrodes_project;
        const bool angler = action == NativeCommand::resident_angler_project;
        const bool jammer = action == NativeCommand::resident_jammer_project;
        const bool walls = action == NativeCommand::resident_runtime_walls_project;
        auto* world = silverfish::native_title_startup::command_world(engine);
        bool accepted{};
        if (resident_status_sequence(status) && world && session::world_package(world) == fields[2])
        {
            if (const auto connection = session::observe(world, session::Seat::guest, fields[2], false);
                connection && !connection->pawns.empty())
            {
                if (const auto visit = joins::ordinary_visit(*connection); visit && visit->session == fields[3] &&
                    visit->visit == fields[4] && visit->scope == fields[5] && connection->pawns.front().name == fields[6])
                {
                    namespace hazards = silverfish::native_anomaly_fields;
                    if (acid) accepted = hazards::apply_ordinary_acid(world, fields[7]);
                    else if (fixed) accepted = hazards::apply_ordinary_fixed(world, fields[7]);
                    else if (ground_fire) accepted = hazards::apply_ordinary_drum_fire(
                        world, connection->pawns.front().actor, fields[4], fields[7]);
                    else if (canisters) accepted = hazards::apply_ordinary_mobile_canisters(world, fields[7]);
                    else if (electrodes) accepted = hazards::apply_ordinary_electrodes(world, fields[7]);
                    else if (angler) accepted = hazards::apply_ordinary_angler(world, fields[7]);
                    else if (jammer)
                    {
                        const auto separator = fields[7].find(';');
                        if (separator != std::string_view::npos)
                        {
                            const auto instance = title_number<std::uint64_t>(fields[7].substr(0, separator));
                            if (instance) accepted = silverfish::native_flood_jammer::apply_ordinary_projection(
                                world, *instance, fields[7].substr(separator + 1));
                        }
                    }
                    else if (walls) accepted = silverfish::native_zone::apply_runtime_walls(world, fields[4], fields[7]);
                    else if (explosion) accepted = hazards::apply_ordinary_stock_explosion(
                        world, connection->pawns.front().actor, fields[4], fields[7]);
                    else if (!body) accepted = hazards::apply_ordinary_breakables(world, fields[7]);
                    else if (fields[7] == "@" && body->ends_with('\n'))
                    {
                        const auto payload = std::string_view{*body}.substr(0, body->size() - 1);
                        if (const auto pages = split_fixed_fields<3>(payload, '\n'); pages && !(*pages)[1].empty() &&
                            !(*pages)[2].empty())
                        {
                            const auto overflow = (*pages)[1] == "-" ? std::string_view{} : (*pages)[1];
                            accepted = hazards::apply_ordinary_breakables(world, (*pages)[0], overflow, (*pages)[2]);
                        }
                        else if (const auto previous = split_fixed_fields<2>(payload, '\n'); previous && !(*previous)[1].empty())
                            accepted = hazards::apply_ordinary_breakables(world, (*previous)[0], (*previous)[1]);
                    }
                }
            }
        }
        std::string reply;
        const auto tag = explosion ? "native-resident-stock-explosion-reply" :
            electrodes ? "native-resident-electrodes-reply" :
            angler ? "native-resident-angler-reply" :
            jammer ? "native-resident-jammer-reply" :
            walls ? "native-runtime-exit-walls-reply" :
            ground_fire ? "native-resident-drum-fire-reply" :
            canisters ? "native-resident-mobile-canisters-reply" :
            acid ? "native-resident-acid-pools-reply" : fixed ? "native-resident-fixed-explosives-reply"
                                                                         : "native-resident-breakables-reply";
        append_loot_columns(reply, {tag,
            "1", fields[0], fields[2], fields[4],
            accepted ? "accepted" : "error"});
        publish_reply_frame(ticket, std::make_shared<const std::string>(std::move(reply)));
    }

    std::optional<std::array<double, 3>> weather_axes(std::span<const std::string_view, 3> fields, double limit)
    {
        std::array<double, 3> result{};
        for (std::size_t index = 0; index < result.size(); ++index)
        {
            const auto axis = title_number<double>(fields[index]);
            if (!axis || !std::isfinite(*axis) || std::abs(*axis) > limit) return {};
            result[index] = *axis;
        }
        return result;
    }

    struct ResidentSpatialListener
    {
        RC::Unreal::AActor* pawn{};
        std::string_view native_binding;
    };

    ResidentSpatialListener resident_spatial_listener(RC::Unreal::UWorld* world, std::string_view area,
        std::string_view requested_area, std::string_view epoch, std::string_view identity,
        std::string_view snapshot, ResidentOwner owner)
    {
        namespace guest = silverfish::native_guest_join;
        namespace host = silverfish::native_host_resume;
        namespace session = silverfish::session_observation;
        const auto scope = split_fixed_fields<3>(identity, '@');
        if (!world || !scope || area != requested_area || !native_scope_id(epoch) ||
            !resident_status_sequence(snapshot)) return {};
        if (owner == ResidentOwner::host)
        {
            const auto current = host::observe_ordinary(world, std::nullopt);
            if (current && current->phase == session::Phase::hosting && current->connection &&
                !current->connection->server_connection && !current->connection->pawns.empty() &&
                current->scope == (*scope)[1] && current->connection->pawns.front().name == (*scope)[2])
                return {current->connection->pawns.front().actor, (*scope)[1]};
        }
        else if (owner == ResidentOwner::guest && guest::ordinary_visit_matches(world, (*scope)[0], epoch, area, (*scope)[1]))
        {
            const auto current = guest::clock_seat(world, epoch, area);
            if (current && RC::to_utf8_string(current->pawn->GetFullName()) == (*scope)[2])
                return {current->pawn, epoch};
        }
        return {};
    }

    void dispatch_resident_scientist_progress(std::int64_t ticket, std::span<const std::string_view> fields,
        std::string_view status, RC::Unreal::UEngine* engine, ResidentOwner owner)
    {
        namespace guest = silverfish::native_guest_join;
        namespace save = silverfish::native_save_scope;
        if (!claim_native_command(ticket, NativeCommand::resident_scientist_progress, fields.size() == 9)) return;
        auto* world = silverfish::native_title_startup::command_world(engine);
        const auto area = silverfish::session_observation::world_package(world);
        const auto topics = title_number<unsigned>(fields[6]);
        const auto readings = title_number<int>(fields[7]), drill = title_number<int>(fields[8]);
        RC::Unreal::UObject* stock{};
        if (area == journal::scientist_map && area == fields[2] && resident_status_sequence(status) && native_scope_id(fields[3]))
        {
            if (owner == ResidentOwner::host && save::selected_id() == fields[3])
            {
                if (const auto participant = resident_guest_save(world, fields[4], fields[5]))
                    stock = participant->host.save;
            }
            else if (owner == ResidentOwner::guest)
            {
                const auto local = resident_spatial_listener(world, area, fields[2], fields[3], fields[4], status, owner);
                if (local.pawn && RC::to_utf8_string(local.pawn->GetFullName()) == fields[5])
                    if (const auto seat = guest::clock_seat(world, fields[3], area); seat && seat->pawn == local.pawn)
                        stock = seat->save;
            }
        }
        const auto progress = stock && topics && readings && drill
            ? journal::merge_scientist_progress(world, stock, {*topics, *readings, *drill}, owner == ResidentOwner::host)
            : std::nullopt;
        std::string reply;
        append_loot_columns(reply, {"native-resident-scientist-progress-reply", "1", fields[0], area,
            fields[3], fields[4], fields[5], fields[6], fields[7], fields[8], progress ? "accepted" : "error"});
        if (progress) append_resident_scientist_progress(reply, area, stock);
        publish_reply_frame(ticket, std::make_shared<const std::string>(std::move(reply)));
    }

    void dispatch_resident_mindcore_guest_lease(std::int64_t ticket, std::span<const std::string_view> fields,
        std::string_view status, RC::Unreal::UEngine* engine)
    {
        if (!claim_native_command(ticket, NativeCommand::resident_mindcore_guest_lease, fields.size() == 6)) return;
        auto* world = silverfish::native_title_startup::command_world(engine);
        const auto area = silverfish::session_observation::world_package(world);
        const auto identity = split_fixed_fields<3>(fields[4], '@');
        const auto listener = resident_spatial_listener(world, area, fields[2], fields[3], fields[4],
            status, ResidentOwner::guest);
        const bool accepted = listener.pawn && area == silverfish::native_mindcore::map &&
            (fields[5] == "held" || fields[5] == "ready");
        if (accepted)
        {
            if (fields[5] == "held") resident_mindcore_guest_lease =
                {listener.pawn, std::string{fields[3]}, BridgeClock::now() + std::chrono::milliseconds{950}};
            else resident_mindcore_guest_lease = {};
        }
        std::string reply;
        append_loot_columns(reply, {"native-spatial-cue-reply", "1", fields[0], fields[1], "connected",
            area, identity ? (*identity)[2] : "-", fields[3],
            accepted ? "accepted" : "error", accepted ? fields[5] : "stock_core_guest_scope_unavailable"});
        publish_reply_frame(ticket, std::make_shared<const std::string>(std::move(reply)));
    }

    void dispatch_resident_tape_project(std::int64_t ticket, std::span<const std::string_view> fields,
        std::string_view status, RC::Unreal::UEngine* engine)
    {
        namespace guest = silverfish::native_guest_join;
        namespace inventory = silverfish::native_authored_pickup;
        if (!claim_native_command(ticket, NativeCommand::resident_tape_project, fields.size() == 8)) return;
        auto* world = silverfish::native_title_startup::command_world(engine);
        const auto area = silverfish::session_observation::world_package(world);
        const auto local = resident_spatial_listener(world, area, fields[2], fields[3], fields[4], status, ResidentOwner::guest);
        std::string result{"native_mosby_tape_projection_scope"};
        if (local.pawn)
            if (const auto seat = guest::clock_seat(world, fields[3], area); seat && seat->pawn == local.pawn &&
                silverfish::native_guest_item::inventory_bootstrap_ready(seat->save))
                result = inventory::project_resident_tape({world, seat->driver, seat->connection, seat->controller,
                    seat->pawn, seat->save}, fields[5], fields[6], fields[7]);
        std::string reply;
        append_loot_columns(reply, {"native-resident-tape-project-reply", "1", fields[0], area, fields[3],
            fields[4], fields[5], fields[6], fields[7], result});
        publish_reply_frame(ticket, std::make_shared<const std::string>(std::move(reply)));
    }

    void dispatch_resident_tape_notice(std::int64_t ticket, std::span<const std::string_view> fields,
        std::string_view status, RC::Unreal::UEngine* engine)
    {
        namespace guest = silverfish::native_guest_join;
        namespace surface = silverfish::native_title_surface;
        if (!claim_native_command(ticket, NativeCommand::resident_tape_notice, fields.size() == 6)) return;
        auto* world = silverfish::native_title_startup::command_world(engine);
        const auto area = silverfish::session_observation::world_package(world);
        const auto local = resident_spatial_listener(world, area, fields[2], fields[3], fields[4], status, ResidentOwner::guest);
        constexpr std::array messages{
            std::pair{"confirm_download", "Exchange a Blank Data Tape for the downloaded data?\nInteract again to confirm."},
            std::pair{"confirm_upload", "Upload your Drill Test Results?\nInteract again to confirm."},
            std::pair{"locked", "The MindCore console is waiting for the Core."},
            std::pair{"missing", "You need the required tape in your backpack."},
            std::pair{"downloaded", "Data downloaded to your tape."},
            std::pair{"compiling", "Compiling the Drill Test Results..."},
            std::pair{"compiled", "Results compiled. Your tape is still in your backpack."},
            std::pair{"unavailable", "The data tape station is unavailable."},
        };
        std::string_view result{"native_mosby_tape_notice_scope"};
        if (const auto message = std::ranges::find_if(messages, [&](const auto& entry) { return fields[5] == entry.first; });
            local.pawn && message != messages.end())
            if (const auto seat = guest::clock_seat(world, fields[3], area); seat && seat->pawn == local.pawn)
            {
                clear_resident_tape_notice();
                if (environment_enabled(L"SILVERFISH_COOP_HEADLESS")) result = "shown";
                else if (auto* widget = surface::show_stock_notice(seat->controller, message->second))
                {
                    const auto duration = fields[5].starts_with("confirm_") || fields[5] == "compiling" ? 12 : 4;
                    resident_tape_notice = {world, widget, std::string{fields[3]}, BridgeClock::now() + std::chrono::seconds{duration}};
                    result = "shown";
                }
                else result = "native_mosby_tape_notice_unavailable";
            }
        std::string reply;
        append_loot_columns(reply, {"native-resident-tape-notice-reply", "1", fields[0], area, fields[3], fields[4], fields[5], result});
        publish_reply_frame(ticket, std::make_shared<const std::string>(std::move(reply)));
    }

    void dispatch_resident_cash_popup(std::int64_t ticket, std::span<const std::string_view> fields,
        std::string_view snapshot, RC::Unreal::UEngine* engine)
    {
        if (!claim_native_command(ticket, NativeCommand::resident_cash_popup, fields.size() >= 6 && fields.size() <= 13)) return;
        auto* world = silverfish::native_title_startup::command_world(engine);
        const auto area = observation::world_package(world);
        const auto epoch = fields[3];
        const auto listener = resident_spatial_listener(world, area, fields[2], epoch, fields[4], snapshot, ResidentOwner::guest);
        std::string queued;
        if (listener.pawn)
        {
            for (const auto field : fields.subspan(5))
            {
                const auto notice = split_fixed_fields<3>(field, '|');
                if (!notice || !native_scope_id((*notice)[0]) || (*notice)[1].size() > 256) continue;
                const auto amount = title_number<int>((*notice)[2]);
                if (!amount || !resident_cash_popups.enqueue(world, listener.pawn, epoch,
                    (*notice)[0], RC::to_generic_string((*notice)[1]), *amount)) continue;
                if (!queued.empty()) queued.push_back(',');
                queued.append((*notice)[0]);
            }
            resident_cash_popups.advance(world, listener.pawn, epoch);
        }
        std::string reply;
        const auto pawn = listener.pawn ? RC::to_utf8_string(listener.pawn->GetFullName()) : std::string{};
        append_loot_columns(reply, {"native-spatial-cue-reply", "1", fields[0], fields[1], "connected", area, pawn, epoch,
            listener.pawn ? "accepted" : "error",
            listener.pawn ? (queued.empty() ? "-" : queued) : "stock_cash_popup_scope_unavailable"});
        publish_reply_frame(ticket, std::make_shared<const std::string>(std::move(reply)));
    }

    void dispatch_resident_voice(std::int64_t ticket, std::span<const std::string_view> fields,
        std::string_view snapshot, RC::Unreal::UEngine* engine, ResidentOwner owner)
    {
        namespace voice = silverfish::native_player_callouts;
        if (!claim_native_command(ticket, NativeCommand::resident_voice, fields.size() >= 6)) return;
        auto* world = silverfish::native_title_startup::command_world(engine);
        const auto area = silverfish::session_observation::world_package(world);
        const auto epoch = fields[3];
        const auto listener = resident_spatial_listener(world, area, fields[2], epoch, fields[4], snapshot, owner);
        std::string played;
        if (listener.pawn)
            for (const auto field : fields.subspan(5))
            {
                const auto cue = split_fixed_fields<7>(field, '|');
                if (!cue || !native_scope_id((*cue)[0])) continue;
                const auto kind = voice::parse_kind((*cue)[1]);
                const auto pitch = title_number<double>((*cue)[3]);
                const auto origin = weather_axes(std::span{*cue}.subspan<4, 3>(), 1.0e7);
                if (!kind || !pitch || !std::isfinite(*pitch) || *pitch <= 0 || *pitch > 3 || !origin) continue;
                if (voice::play(world, listener.pawn, listener.native_binding,
                    {(*cue)[0], *kind, (*cue)[2], *pitch, *origin}) == voice::Playback::unavailable) continue;
                if (!played.empty()) played.push_back(',');
                played.append((*cue)[0]);
            }
        std::string reply;
        const auto name = listener.pawn ? RC::to_utf8_string(listener.pawn->GetFullName()) : std::string{};
        append_loot_columns(reply, {"native-spatial-cue-reply", "1", fields[0], fields[1],
            owner == ResidentOwner::host ? "hosting" : "connected", area, name, epoch,
            listener.pawn ? "accepted" : "error",
            listener.pawn ? (played.empty() ? "-" : played) : "stock_voice_scope_unavailable"});
        publish_reply_frame(ticket, std::make_shared<const std::string>(std::move(reply)));
    }

    void dispatch_resident_avatar(std::int64_t ticket, std::span<const std::string_view> fields,
        std::string_view snapshot, RC::Unreal::UEngine* engine, ResidentOwner owner,
        const std::shared_ptr<const std::string>& body)
    {
        if (!claim_native_command(ticket, NativeCommand::resident_avatar, fields.size() == 5)) return;
        auto* world = silverfish::native_title_startup::command_world(engine);
        const auto area = observation::world_package(world);
        const auto epoch = fields[3];
        const auto identity = split_fixed_fields<3>(fields[4], '@');
        const auto listener = resident_spatial_listener(world, area, fields[2], epoch, fields[4], snapshot, owner);
        bool applied{};
        if (identity && listener.pawn && native_scope_id((*identity)[0]) && body &&
            !body->empty() && body->size() <= avatar_body_limit && body->back() == '\n')
        {
            ResidentAvatarProjection next{world, listener.pawn, std::string{(*identity)[0]}, std::string{epoch},
                std::string{(*identity)[1]}, area, {}, {}};
            std::string_view lines{*body};
            if (lines == "-\n") lines = {};
            while (!lines.empty())
            {
                const auto end = lines.find('\n');
                if (end == lines.npos) break;
                const auto line = lines.substr(0, end);
                if (line.starts_with("party\t"))
                {
                    auto member = party_hud_row(line);
                    if (!member || next.party.size() >= party_peer_limit ||
                        std::ranges::find(next.party, member->player_id, &ResidentAvatarProjection::PartyMember::player_id) !=
                            next.party.end()) break;
                    next.party.push_back(std::move(*member));
                }
                else
                {
                    auto row = resident_avatar_row(line, next.session, epoch, area);
                    if (!row || next.peers.size() >= avatar_peer_limit ||
                        std::ranges::find(next.peers, row->player_id, &appearance::Descriptor::player_id) != next.peers.end())
                        break;
                    next.peers.push_back(std::move(*row));
                }
                lines.remove_prefix(end + 1);
            }
            if (lines.empty())
            {
                avatar_projection = std::move(next);
                applied = true;
            }
        }
        std::string reply;
        const auto name = listener.pawn ? RC::to_utf8_string(listener.pawn->GetFullName()) : std::string{"-"};
        append_loot_columns(reply, {"native-spatial-cue-reply", "1", fields[0], fields[1],
            owner == ResidentOwner::host ? "hosting" : "connected", area, name, epoch,
            applied ? "accepted" : "error", applied ? "staged" : "stock_avatar_scope_unavailable"});
        publish_reply_frame(ticket, std::make_shared<const std::string>(std::move(reply)));
    }

    void dispatch_resident_weapon_cues(std::int64_t ticket, std::span<const std::string_view> fields,
        std::string_view snapshot, RC::Unreal::UEngine* engine, ResidentOwner owner)
    {
        namespace effects = silverfish::native_weapon_cues;
        if (!claim_native_command(ticket, NativeCommand::resident_weapon_cues, fields.size() >= 6)) return;
        auto* world = silverfish::native_title_startup::command_world(engine);
        const auto area = silverfish::session_observation::world_package(world);
        const auto epoch = fields[3];
        const bool hosting = owner == ResidentOwner::host;
        auto* pawn = resident_spatial_listener(world, area, fields[2], epoch, fields[4], snapshot, owner).pawn;
        std::string message;
        struct PickupPlayback
        {
            RC::Unreal::FWeakObjectPtr world, pawn;
            std::string visit;
            std::deque<std::string> played;
        };
        static PickupPlayback pickups;
        if (pawn && (pickups.world.Get() != world || pickups.pawn.Get() != pawn || pickups.visit != epoch))
            pickups = {world, pawn, std::string{epoch}, {}};
        if (pawn)
            for (const auto text : fields.subspan(5))
            {
                if (const auto pickup = split_fixed_fields<6>(text, '|'); pickup && (*pickup)[1] == "pickup")
                {
                    const auto operation = (*pickup)[0];
                    const auto position = weather_axes(std::span{*pickup}.subspan<3, 3>(), 1.e7);
                    if (!native_scope_id(operation) || !position) continue;
                    if (std::ranges::find(pickups.played, operation) == pickups.played.end())
                    {
                        if (!silverfish::resident_avatar_equipment::play_pickup(world, pawn, (*pickup)[2], *position))
                            continue;
                        if (pickups.played.size() >= 32) pickups.played.pop_front();
                        pickups.played.emplace_back(operation);
                    }
                    if (!message.empty()) message.push_back(',');
                    message.append(operation);
                    continue;
                }
                if (const auto decal = split_fixed_fields<13>(text, '|'); decal && (*decal)[1] == "bullet-decal")
                {
                    const auto serial = unsigned_field((*decal)[0]);
                    const auto point = weather_axes(std::span{*decal}.subspan<4, 3>(), 1.e7);
                    const auto rotation = weather_axes(std::span{*decal}.subspan<7, 3>(), 180.);
                    const auto size = weather_axes(std::span{*decal}.subspan<10, 3>(), 128.);
                    if (serial && *serial && *serial < 1'000'000'000'000'000 && point && rotation && size &&
                        silverfish::native_guest_primary_input::play_resident_decal(
                            world, (*decal)[2], (*decal)[3], *point, *rotation, *size))
                    {
                        if (!message.empty()) message.push_back(',');
                        message.append(std::format("{}:bullet_decal", *serial));
                    }
                    continue;
                }
                if (const auto bolt = split_fixed_fields<11>(text, '|'); bolt && (*bolt)[1] == "bolt-flight")
                {
                    const std::span<const std::string_view> row{*bolt};
                    const auto serial = unsigned_field(row[0]);
                    const auto origin = weather_axes(row.subspan<2, 3>(), 1.0e7);
                    const auto impact = weather_axes(row.subspan<5, 3>(), 1.0e7);
                    const auto angles = weather_axes(row.subspan<8, 3>(), 180.0);
                    if (serial && *serial && *serial < 1'000'000'000'000'000 && origin && impact && angles &&
                        silverfish::native_anomaly_fields::play_ordinary_short_bolt(world, pawn, *origin, *impact, *angles))
                    {
                        if (!message.empty()) message.push_back(',');
                        message.append(std::format("{}:bolt_flight", *serial));
                    }
                    continue;
                }
                if (const auto swing = split_fixed_fields<7>(text, '|'); swing && (*swing)[1] == "npc-melee")
                {
                    const auto serial = unsigned_field((*swing)[0]);
                    const auto rate = title_number<double>((*swing)[4]);
                    const auto blend_in = title_number<double>((*swing)[5]);
                    const auto blend_out = title_number<double>((*swing)[6]);
                    if (!hosting && serial && *serial && *serial < 1'000'000'000'000'000 && rate && blend_in &&
                        blend_out && silverfish::campaign_npc::offer_resident_melee(
                            world, epoch, (*swing)[2], (*swing)[3], *rate, *blend_in, *blend_out))
                    {
                        if (!message.empty()) message.push_back(',');
                        message.append(std::format("{}:npc_melee", *serial));
                    }
                    continue;
                }
                if (const auto use = split_fixed_fields<7>(text, '|'); use && (*use)[1] == "throw-sound")
                {
                    const auto serial = unsigned_field((*use)[0]);
                    const auto source = title_number<std::int32_t>((*use)[6]);
                    const auto location = weather_axes(std::span{*use}.subspan<3, 3>(), 1.0e7);
                    const auto local = silverfish::native_stock_footsteps::player_id(world, pawn);
                    if (serial && *serial && *serial < 1'000'000'000'000'000 && source && *source >= 0 &&
                        local && *local != *source && location && effects::play_throw_sound(pawn, (*use)[2], *location))
                    {
                        avatar_motion::signal(world, epoch, *source, avatar_motion::Action::toss, .55);
                        if (!message.empty()) message.push_back(',');
                        message.append(std::format("{}:throw_sound", *serial));
                    }
                    continue;
                }
                if (const auto use = split_fixed_fields<7>(text, '|'); use && (*use)[1] == "consume")
                {
                    namespace equipment = silverfish::resident_avatar_equipment;
                    const auto serial = unsigned_field((*use)[0]);
                    const auto player = title_number<std::int32_t>((*use)[6]);
                    const auto location = weather_axes(std::span{*use}.subspan<3, 3>(), 1.0e7);
                    if (serial && *serial && *serial < 1'000'000'000'000'000 && player && *player >= 0 && location)
                    {
                        const auto played = equipment::play_consumable(world, pawn, epoch, *player, (*use)[2], *location);
                        if (played & equipment::use_audio)
                        {
                            if (!message.empty()) message.push_back(',');
                            message.append(std::format("{}:consume", *serial));
                        }
                        if (played & equipment::use_visual)
                        {
                            if (!message.empty()) message.push_back(',');
                            message.append(std::format("{}:consume_visual", *serial));
                        }
                    }
                    continue;
                }
                const auto melee = split_fixed_fields<6>(text, '|');
                if (melee && (*melee)[1] == "melee")
                {
                    const auto serial = unsigned_field((*melee)[0]);
                    const auto player = title_number<std::int32_t>((*melee)[2]);
                    const auto duration = title_number<double>((*melee)[4]);
                    const auto fraction = title_number<double>((*melee)[5]);
                    if (serial && *serial && *serial < 1'000'000'000'000'000 && player && *player >= 0 &&
                        duration && fraction && silverfish::resident_avatar_motion::play_melee(
                            world, epoch, *player, (*melee)[3], *duration, *fraction))
                    {
                        if (!message.empty()) message.push_back(',');
                        message.append(std::format("{}:melee", *serial));
                    }
                    continue;
                }
                if (melee && ((*melee)[1] == "npc-impact" || (*melee)[1] == "melee-impact"))
                {
                    const auto serial = unsigned_field((*melee)[0]);
                    const auto point = weather_axes(std::span{*melee}.subspan<3, 3>(), 1.0e7);
                    const bool npc = (*melee)[1] == "npc-impact";
                    if (serial && *serial && *serial < 1'000'000'000'000'000 && point &&
                        effects::play_impact(pawn, (*melee)[2], *point, npc))
                    {
                        if (!message.empty()) message.push_back(',');
                        message.append(std::format("{}:{}", *serial, npc ? "npc_impact" : "melee_impact"));
                    }
                    continue;
                }
                if (const auto cycle = split_fixed_fields<5>(text, '|'); cycle && (*cycle)[1] == "cycle")
                {
                    const auto serial = unsigned_field((*cycle)[0]);
                    const auto player = title_number<std::int32_t>((*cycle)[2]);
                    if (serial && *serial && *serial < 1'000'000'000'000'000 && player && *player >= 0 &&
                        silverfish::content_paths::item_class((*cycle)[3], 160) &&
                        silverfish::content_paths::asset((*cycle)[4], 192) &&
                        silverfish::resident_avatar_equipment::play_cycle(world, pawn, epoch, *player, (*cycle)[3], (*cycle)[4]))
                    {
                        if (!message.empty()) message.push_back(',');
                        message.append(std::format("{}:cycle", *serial));
                    }
                    continue;
                }
                const auto dry = split_fixed_fields<5>(text, '|');
                const auto shot = dry ? std::nullopt : split_fixed_fields<11>(text, '|');
                const auto recoil = dry || shot ? std::nullopt : split_fixed_fields<19>(text, '|');
                if (!dry && !shot && !recoil) continue;
                const auto row = dry ? std::span<const std::string_view>{*dry} : shot
                    ? std::span<const std::string_view>{*shot} : std::span<const std::string_view>{*recoil};
                const auto serial = unsigned_field(row[0]);
                const auto point = weather_axes(row.subspan<2, 3>(), 1.0e7);
                if (!serial || !*serial || *serial >= 1'000'000'000'000'000 || !point) continue;
                std::string receipt;
                if (dry && row[1] == "dry")
                {
                    if (effects::play(pawn, "dry", *point, {}, 0, 1, 0) & effects::audio)
                        receipt = std::format("{}:dry", *serial);
                }
                else if (shot || recoil)
                {
                    const auto angles = weather_axes(row.subspan<5, 3>(), 180.0);
                    const auto mix = weather_axes(row.subspan<8, 3>(), 26.0);
                    if (!angles || !mix || (*mix)[0] < 0 || (*mix)[0] > 10 || (*mix)[1] < 0 ||
                        (*mix)[1] > 10 || (*mix)[2] > 24) continue;
                    const auto cue = effects::play(pawn, row[1], *point, *angles,
                        (*mix)[0], (*mix)[1], (*mix)[2]);
                    bool kicked{};
                    if (recoil)
                    {
                        const auto player = title_number<std::int32_t>(row[11]);
                        const auto offset = weather_axes(row.subspan<12, 3>(), 30.);
                        const auto rotation = weather_axes(row.subspan<15, 3>(), 45.);
                        const auto recovery = title_number<double>(row[18]);
                        kicked = player && *player >= 0 && offset && rotation && recovery &&
                            silverfish::resident_avatar_equipment::play_recoil(world, pawn, epoch, *player,
                                row[1], *offset, *rotation, *recovery);
                    }
                    if (cue || kicked)
                        receipt = std::format("{}:{}:{}:{}:{}", *serial, (cue & effects::particles) != 0 ? 1 : 0,
                            (cue & effects::audio) != 0 ? 1 : 0, (cue & effects::sound) != 0 ? 1 : 0, kicked ? 1 : 0);
                }
                if (receipt.empty()) continue;
                if (!message.empty()) message.push_back(',');
                message.append(receipt);
            }
        std::string reply;
        const auto pawn_name = pawn ? RC::to_utf8_string(pawn->GetFullName()) : std::string{"-"};
        append_loot_columns(reply, {"native-spatial-cue-reply", "1", fields[0], fields[1], hosting ? "hosting" : "connected",
            area, pawn_name, epoch, pawn ? "accepted" : "error",
            pawn ? std::string_view{message} : "weapon_cue_scope_unavailable"});
        publish_reply_frame(ticket, std::make_shared<const std::string>(std::move(reply)));
    }

    void dispatch_resident_weather(std::int64_t ticket, NativeCommand action,
        std::span<const std::string_view> fields, std::string_view status, RC::Unreal::UEngine* engine)
    {
        namespace guest = silverfish::native_guest_join;
        namespace effects = silverfish::native_guest_lightning;
        if (!claim_native_command(ticket, action, resident_weather_field_count(action, fields.size()))) return;
        auto* world = silverfish::native_title_startup::command_world(engine);
        const auto sequence = resident_status_sequence(status);
        if (action == NativeCommand::resident_world_view)
        {
            auto reply = silverfish::native_guest_world_view::apply_ordinary(world, fields, sequence);
            publish_reply_frame(ticket, std::make_shared<const std::string>(std::move(reply)));
            return;
        }
        if (action == NativeCommand::resident_storm)
        {
            auto reply = silverfish::native_guest_storm_ambience::apply_ordinary(world, fields, sequence);
            publish_reply_frame(ticket, std::make_shared<const std::string>(std::move(reply)));
            return;
        }
        const auto area = silverfish::session_observation::world_package(world);
        const auto visit = fields[2], serial_text = fields[3];
        const auto serial = unsigned_field(serial_text);
        const auto seat = world && sequence && native_scope_id(visit) && serial && *serial > 0 && *serial < 0x80000000
            ? guest::clock_seat(world, visit, area) : std::nullopt;
        const auto name = seat ? RC::to_utf8_string(seat->pawn->GetFullName()) : std::string{};
        std::string reply;
        if (action == NativeCommand::resident_siren)
        {
            std::string_view result = "guest_weather_siren_scope_unavailable";
            const auto cue = title_number<int>(fields[5]);
            const auto duration = title_number<double>(fields[6]);
            if (seat && cue && *cue >= 1 && *cue <= 4 && duration &&
                std::isfinite(*duration) && *duration >= .2 && *duration <= 120.)
                result = effects::play_siren_ordinary(world, visit, area, *serial, fields[4], *cue, *duration);
            const bool played = result == "stock weather siren played" || result == "weather siren already played";
            append_loot_columns(reply, {"native-weather-siren-reply", "1", fields[0], area, name, visit, serial_text,
                played ? "accepted" : "error", result});
        }
        else
        {
            effects::Playback played{};
            const auto point = weather_axes(fields.subspan<4, 3>(), 1.0e7);
            const auto angles = weather_axes(fields.subspan<7, 3>(), 360.);
            if (seat && point && angles)
                played = effects::play_ordinary(world, visit, area, *serial, *point, *angles);
            const std::string_view result = played.status ? played.status : "guest_weather_lightning_scope_unavailable";
            const bool accepted = result == "played" || result == "duplicate";
            append_loot_columns(reply, {"native-spatial-cue-reply", "1", fields[0], fields[1], "connected",
                area, name, visit, accepted ? "accepted" : "error", result});
            if (accepted && result == "played")
                append_loot_columns(reply, {"native-weather-lightning-played", visit, serial_text,
                    fields[4], fields[5], fields[6], fields[7], fields[8], fields[9],
                    played.flags[0] ? "1" : "0", played.flags[1] ? "1" : "0",
                    played.flags[2] ? "1" : "0", played.flags[3] ? "1" : "0"});
        }
        publish_reply_frame(ticket, std::make_shared<const std::string>(std::move(reply)));
    }

    std::optional<std::size_t> journal_entries(std::string_view text, std::span<std::string_view> entries)
    {
        if (text == "-") return 0;
        std::size_t count{};
        while (!text.empty() && count < entries.size())
        {
            const auto separator = text.find(',');
            const auto row = text.substr(0, separator);
            if (row.empty() || row.size() > journal::row_bytes_limit) return {};
            entries[count++] = row;
            if (separator == text.npos) return count;
            text.remove_prefix(separator + 1);
        }
        return {};
    }

    silverfish::stock_board_contract::Result resident_board_result(const observation::Snapshot& connection,
        std::span<const std::string_view> fields, silverfish::stock_board_contract::Source source)
    {
        namespace contract = silverfish::stock_board_contract;
        using Receipt = ResidentMutationReceipt<contract::Result>;
        // The worker serializes host board settlements. Retain the latest result
        // even if its mailbox ticket expires while the game is applying it.
        static thread_local std::optional<Receipt> receipt;
        auto* canonical = Receipt::save(connection);
        const std::array identity{fields[0], fields[1], fields[2], fields[4], fields[5], fields[6]};
        if (receipt && !receipt->belongs_to(connection)) receipt.reset();
        if (fields[3] == "recover")
        {
            if (fields.size() == 7 && canonical && receipt && std::ranges::equal(receipt->identity, identity))
            {
                if (!receipt->result.accepted) return receipt->result;
                if (const auto wallet = wallets::Wallet::read_balances(canonical))
                {
                    auto recovered = receipt->result;
                    append_loot_columns(recovered.row, {"wallet", std::to_string(wallet->cash)});
                    return recovered;
                }
            }
            return {false, "native_board_contract_receipt_unavailable", {}};
        }
        if (fields[3] == "apply" && receipt && receipt->identity.front() == fields[0])
            return {false, "native_board_contract_command_id_reused", {}};
        auto result = contract::action(connection, fields[4], fields[5], fields[6], fields[2], fields[3],
            fields.subspan(7), source);
        if (fields[3] == "apply" && canonical && native_scope_id(fields[0]))
            receipt = Receipt{connection.world, canonical, {identity.begin(), identity.end()}, result};
        return result;
    }

    void dispatch_resident_quest(std::int64_t ticket, NativeCommand action,
        std::span<const std::string_view> fields, RC::Unreal::UEngine* engine,
        const std::shared_ptr<const std::string>& body)
    {
        namespace contract = silverfish::stock_board_contract;
        if (!claim_native_command(ticket, action, resident_quest_field_count(action, fields.size()))) return;
        auto* world = silverfish::native_title_startup::command_world(engine);
        const auto area = observation::world_package(world);
        const auto publish = [ticket](std::string reply) {
            publish_reply_frame(ticket, std::make_shared<const std::string>(std::move(reply)));
        };
        if (action == NativeCommand::resident_board_view)
        {
            publish(board_view::apply_ordinary(world, fields, body ? std::string_view{*body} : std::string_view{}));
            return;
        }
        if (action == NativeCommand::resident_quest_xp)
        {
            namespace saves = silverfish::native_host_guest_save;
            const auto pawn = fields[3], character = fields[4], operation = fields[5];
            const auto amount = title_number<int>(fields[6]);
            contract::DetachedQuestXpResult result{false, "stock_quest_xp_scope_unavailable", 0, 0};
            if (world && area == fields[2] && native_scope_id(operation) && amount && *amount > 0)
            {
                const auto host = silverfish::native_host_resume::observe_ordinary(world, std::nullopt);
                if (host && host->phase == observation::Phase::hosting && host->roster &&
                    host->connection && !host->connection->pawns.empty())
                {
                    auto* canonical = host->connection->pawns.front().save;
                    // A retry can outlive the pawn. Use only the detached save retained before the request.
                    auto* save = pawn == "-" ? saves::find_retained(*host->roster, canonical, host->scope, character)
                        : saves::find_live(*host->roster, canonical, host->scope, character, pawn);
                    if (save)
                    {
                        auto cached = std::ranges::find_if(resident_quest_xp_receipts, [&](const auto& receipt) {
                            return receipt.save.Get() == save && receipt.operation == operation;
                        });
                        if (cached != resident_quest_xp_receipts.end())
                        {
                            if (*amount == cached->amount) result = cached->result;
                            else result.message = "stock_quest_xp_operation_conflict";
                        }
                        else
                        {
                            auto& receipts = resident_quest_xp_receipts;
                            if (receipts.size() >= 64)
                            {
                                // The latest receipt for each live save may still be awaiting acknowledgement.
                                for (auto old = receipts.begin(); old != receipts.end(); ++old)
                                {
                                    auto* previous_save = old->save.Get();
                                    if (previous_save && std::none_of(std::next(old), receipts.end(), [=](const auto& newer) {
                                            return newer.save.Get() == previous_save;
                                        })) continue;
                                    receipts.erase(old);
                                    break;
                                }
                            }
                            if (receipts.size() < 64)
                            {
                                auto& entry = receipts.emplace_back(ResidentQuestXpReceipt{save, std::string{operation}, *amount, {}});
                                result = contract::grant_detached_quest_xp(save, canonical, *amount);
                                if (result.applied || result.message.starts_with("mutation_unverified_")) entry.result = result;
                                else receipts.pop_back();
                            }
                            else result.message = "stock_quest_xp_receipt_capacity";
                        }
                    }
                }
            }
            std::string reply;
            append_loot_columns(reply, {"native-resident-quest-xp-reply", "1", fields[0], area, pawn, character,
                operation, result.applied ? "accepted" : "error", result.message,
                std::to_string(result.before), std::to_string(result.after),
                std::to_string(result.earned_before), std::to_string(result.earned_after)});
            publish(std::move(reply));
            return;
        }
        if (action == NativeCommand::resident_quest_xp_project)
        {
            namespace guest = silverfish::native_guest_join;
            const auto session = fields[2], visit = fields[3], scope = fields[5], pawn = fields[6];
            const auto earned = title_number<int>(fields[7]);
            contract::DetachedQuestXpResult result{false, "stock_quest_xp_guest_scope_unavailable"};
            if (world && area == fields[4] && earned && *earned >= 0 &&
                guest::ordinary_visit_matches(world, session, visit, area, scope))
            {
                if (const auto seat = guest::clock_seat(world, visit, area);
                    seat && RC::to_utf8_string(seat->pawn->GetFullName()) == pawn &&
                    silverfish::native_guest_item::inventory_bootstrap_ready(seat->save))
                    result = contract::project_guest_quest_xp(seat->save, *earned);
            }
            std::string reply;
            append_loot_columns(reply, {"native-resident-quest-xp-project-reply", "1", fields[0], session, visit, area,
                scope, pawn, fields[7], result.applied ? "accepted" : "error", result.message,
                std::to_string(result.before), std::to_string(result.after),
                std::to_string(result.earned_before), std::to_string(result.earned_after)});
            publish(std::move(reply));
            return;
        }
        if (action == NativeCommand::resident_quest_project)
        {
            namespace guest = silverfish::native_guest_join;
            std::array<std::string_view, journal::row_limit + journal::campaign_flag_limit + journal::note_limit> entries{};
            auto text = fields[4];
            if (body && body->ends_with('\n')) text = std::string_view{*body}.substr(0, body->size() - 1);
            const auto count = journal_entries(text, entries);
            const auto visit = fields[2];
            std::string_view status = "stock_quest_journal_scope_unavailable";
            std::size_t applied{};
            std::string readback;
            const auto save_scope = fields[5], pawn = fields[6], session = fields[8];
            if (world && area == fields[3] && count && guest::ordinary_visit_matches(world, session, visit, area, save_scope))
            {
                if (const auto seat = guest::clock_seat(world, visit, area);
                    seat && RC::to_utf8_string(seat->pawn->GetFullName()) == pawn)
                {
                    const auto receipts = fields[7] == "-" ? std::span<const std::string_view>{} : fields.subspan(5, 3);
                    const auto result = journal::project(world, visit, area, std::span(entries).first(*count), receipts);
                    status = result.status;
                    applied = result.count;
                    if (status == "applied" || status == "partial")
                    {
                        readback = journal::guest_rows(world);
                        if (readback.empty()) status = "native_quest_journal_readback_mismatch";
                    }
                }
            }
            std::string reply;
            append_loot_columns(reply, {"native-stock-quest-journal-reply", "1", fields[0], "connected", area, visit,
                status == "applied" || status == "partial" ? "accepted" : "error", status, std::to_string(applied)});
            reply.append(readback);
            publish(std::move(reply));
            return;
        }
        const auto host = silverfish::native_host_resume::observe_ordinary(world, std::nullopt);
        const auto* connection = host && host->phase == observation::Phase::hosting && host->connection
            ? &*host->connection : nullptr;
        if (action == NativeCommand::resident_quest_dialogue)
        {
            namespace saves = silverfish::native_host_guest_save;
            auto result = std::string_view{"stock_dialogue_scope_unavailable"};
            const auto visit = unsigned_field(fields[5]);
            if (connection && host->roster && !connection->pawns.empty() && area == fields[2] &&
                native_scope_id(fields[3]) && visit && *visit &&
                saves::find_live(*host->roster, connection->pawns.front().save, host->scope, fields[6], fields[7]))
            {
                const auto member = std::ranges::find(host->roster->guests, fields[7], &observation::RosterMember::pawn_name);
                if (member != host->roster->guests.end())
                    try { result = journal::settle_dialogue(*connection, *visit, fields[3], fields[4], member->pawn); }
                    catch (const std::exception&) { result = "stock_dialogue_journal_unavailable"; }
            }
            std::string reply;
            append_loot_columns(reply, {"native-resident-stock-dialogue-reply", "1", fields[0],
                fields[2], fields[3], fields[4], fields[5], fields[6], fields[7], result});
            publish(std::move(reply));
            return;
        }
        if (action == NativeCommand::resident_quest_photo)
        {
            namespace saves = silverfish::native_host_guest_save;
            auto result = std::string_view{"stock_photo_scope_unavailable"};
            const auto visit = unsigned_field(fields[7]);
            if (connection && host->roster && !connection->pawns.empty() && area == fields[2] &&
                native_scope_id(fields[3]) && visit && *visit &&
                saves::find_live(*host->roster, connection->pawns.front().save, host->scope, fields[8], fields[9]))
            {
                try { result = journal::settle_photo(*connection, *visit, fields[3], fields[4], fields[5], fields[6]); }
                catch (const std::exception&) { result = "stock_photo_progress_unavailable"; }
            }
            std::string reply;
            append_loot_columns(reply, {"native-resident-stock-photo-reply", "1", fields[0],
                fields[2], fields[3], fields[4], fields[5], fields[6], fields[7], fields[8], fields[9], result});
            publish(std::move(reply));
            return;
        }
        if (action == NativeCommand::resident_quest_capture)
        {
            auto rows = connection && area == fields[2] ? journal::canonical_rows(*connection) : std::string{};
            std::string reply;
            append_loot_columns(reply, {"native-stock-quest-journal-reply", "1", fields[0], "hosting", area, "-",
                rows.empty() ? "error" : "accepted",
                rows.empty() ? "stock_quest_journal_scope_unavailable" : "captured", "-"});
            reply.append(rows);
            publish(std::move(reply));
            return;
        }

        const bool recovering = action != NativeCommand::resident_board_catalog &&
            fields.size() == 7 && fields[3] == "recover";
        contract::Result result{false,
            recovering ? "native_board_contract_receipt_unavailable" : "stock_board_contract_scope_unavailable", {}};
        if (connection)
        {
            if (action == NativeCommand::resident_board_catalog)
                result = contract::catalog(*connection, fields[2], fields[3],
                    fields.size() >= 5 ? fields[4] : "-", fields.size() == 6 ? fields[5] : "-");
            else
            {
                auto source = contract::Source::board;
                if (action == NativeCommand::resident_broker_station) source = contract::Source::broker_station;
                if (action == NativeCommand::resident_broker_offer) source = contract::Source::broker_dialogue;
                if (action == NativeCommand::resident_dialogue_turnin) source = contract::Source::dialogue_turnin;
                result = resident_board_result(*connection, fields, source);
            }
        }
        std::string reply;
        append_loot_columns(reply, {"native-board-menu-reply", "1", fields[0], "hosting", area,
            result.accepted ? "accepted" : "error", result.message});
        reply.append(result.row);
        publish(std::move(reply));
    }

    void dispatch_resident_rest(std::int64_t ticket, NativeCommand action,
        std::span<const std::string_view> fields, RC::Unreal::UEngine* engine)
    {
        namespace rest = silverfish::native_stock_rest;
        const bool inspect = action == NativeCommand::resident_rest_inspect;
        if (!claim_native_command(ticket, action, fields.size() == (inspect ? 5 : 8))) return;
        auto* world = silverfish::native_title_startup::command_world(engine);
        const auto area = observation::world_package(world);
        const auto host = world ? silverfish::native_host_resume::observe_ordinary(world, std::nullopt) : std::nullopt;
        rest::Result result{rest::Outcome::refused, "native_rest_scope_unavailable"};
        if (host && host->phase == observation::Phase::hosting && host->connection && !host->connection->pawns.empty() &&
            fields[2] == area && fields[3] == host->connection->pawns.front().name)
        {
            if (inspect) result = rest::inspect_ordinary(*host, fields[4]);
            else
            {
                const auto sequence = unsigned_field(fields[5]);
                const auto hours = title_number<int>(fields[6]);
                if (sequence && *sequence && hours && (fields[7] == "0" || fields[7] == "1"))
                    result = rest::apply_ordinary(*host, fields[4], *sequence, *hours, fields[7] == "1");
            }
        }
        constexpr std::array outcomes{"refused", "inspected", "applied", "unverified"};
        std::string reply;
        append_loot_columns(reply, {"native-resident-rest-reply", "1", fields[0], inspect ? "inspect" : "apply",
            fields[2], fields[3], fields[4], inspect ? "-" : fields[5],
            outcomes[static_cast<std::size_t>(result.outcome)], result.reason.empty() ? "-" : result.reason});
        if (result.rest)
        {
            const auto& state = *result.rest;
            append_loot_columns(reply, {"native-rest", state.map, state.pawn, state.actor, state.bed, state.level,
                state.eligible ? "1" : "0", state.reason, std::to_string(state.points),
                std::to_string(state.distance), std::to_string(state.range), state.insomnia ? "1" : "0",
                std::to_string(state.location[0]), std::to_string(state.location[1]), std::to_string(state.location[2]),
                inspect ? "-" : std::to_string(state.hours), std::to_string(state.before), std::to_string(state.after),
                state.ping});
        }
        publish_reply_frame(ticket, std::make_shared<const std::string>(std::move(reply)));
    }

    void dispatch_resident_take_ammo(std::int64_t ticket, NativeCommand action,
        std::span<const std::string_view> fields, std::string_view status, RC::Unreal::UEngine* engine)
    {
        namespace items = silverfish::native_guest_item;
        namespace guest = silverfish::native_guest_join;
        namespace saves = silverfish::native_host_guest_save;
        const bool local = action == NativeCommand::resident_take_ammo_guest;
        if (!claim_native_command(ticket, action, fields.size() == 9)) return;
        auto* world = silverfish::native_title_startup::command_world(engine);
        const auto area = observation::world_package(world);
        const auto expected = title_number<int>(fields[8]);
        const auto pawn_name = fields[local ? 6 : 2];
        const auto source = fields[local ? 7 : 3];
        items::TakeAmmoResult outcome;
        outcome.status = "native_inventory_take_ammo_refused_scope";
        if (world && expected && *expected > 0)
        {
            if (local)
            {
                const auto guest_session = guest::observe_ordinary(world, std::nullopt);
                if (guest_session && guest_session->phase == observation::Phase::connected &&
                    guest_session->connection && !guest_session->connection->pawns.empty())
                {
                    const auto& snapshot = *guest_session->connection;
                    if (const auto visit = guest::ordinary_visit(snapshot); visit &&
                        std::array{visit->session, visit->visit, visit->map, visit->scope} ==
                            std::array{fields[2], fields[3], fields[4], fields[5]} &&
                        snapshot.pawns.front().name == pawn_name)
                    {
                        const items::InventoryBootstrapVisit lease{visit->session, visit->visit, visit->map,
                            visit->scope, pawn_name};
                        outcome = items::take_ammo_ordinary(world, lease, snapshot.pawns.front().actor, visit->save,
                            source, *expected);
                    }
                }
            }
            else
            {
                const auto host = silverfish::native_host_resume::observe_ordinary(world, std::nullopt);
                if (host && host->phase == observation::Phase::hosting && host->connection &&
                    host->roster && !host->connection->pawns.empty())
                {
                    const auto& roster = *host->roster;
                    auto* stock = host->connection->pawns.front().save;
                    auto* save = saves::find_live(roster, stock, host->scope, fields[5], pawn_name);
                    const auto member = std::ranges::find(roster.guests, pawn_name, &observation::RosterMember::pawn_name);
                    if (save && member != roster.guests.end())
                        outcome = items::take_ammo_detached(member->pawn, save, source, fields[4], *expected,
                            fields[6], fields[7]);
                }
            }
        }

        std::string reply;
        if (local)
        {
            append_loot_columns(reply, {"native-resident-take-ammo-reply", "1", fields[0], "connected", area,
                pawn_name, source, outcome.accepted ? "accepted" : "error", outcome.status});
        }
        else
        {
            reply = "native-inventory-action-reply\t1\nschema\t1\n";
            append_loot_columns(reply, {"seq", std::to_string(resident_status_sequence(status))});
            append_loot_columns(reply, {"ack", fields[0], outcome.accepted ? "accepted" : "error", outcome.status});
            append_loot_columns(reply, {"session", "host", "hosting", area, "0", "0"});
        }
        if (outcome.accepted)
            append_loot_columns(reply, {take_ammo_host_action, area, pawn_name, source, outcome.created_guid,
                outcome.ammo_class, std::to_string(outcome.before), std::to_string(outcome.remaining),
                std::to_string(outcome.taken), outcome.weapon_class});
        publish_reply_frame(ticket, std::make_shared<const std::string>(std::move(reply)));
    }

    struct PartyProjection
    {
        RC::Unreal::FWeakObjectPtr world, pawn, save;
        std::string scope, visit;
        std::int64_t sequence{};
        party_view::State state{};

        bool matches(const party_view::Target& target) const
        {
            return world.Get() == target.world && pawn.Get() == target.pawn && save.Get() == target.save &&
                scope == target.scope && visit == target.visit;
        }
    };

    std::vector<PartyProjection> resident_party_projections;

    void clear_resident_party()
    {
        death::retire_resident_host();
        party_view::clear();
        resident_party_projections.clear();
        clear_resident_wipe();
    }

    void project_resident_guest_sprints(const silverfish::native_host_resume::OrdinaryObservation& host,
        std::span<const silverfish::native_host_guest_save::LiveGuest> guests)
    {
        GuestSprintFrame pending;
        {
            std::lock_guard lock(mutex);
            if (guest_sprint_frame.fields.empty()) return;
            pending = std::exchange(guest_sprint_frame, {});
        }
        if (pending.expires <= BridgeClock::now()) return;
        constexpr std::size_t first_guest = 3;
        const auto fields = parse_native_command(pending.fields, first_guest + 3 * observation::host_roster_limit);
        const auto& local = host.connection->pawns.front();
        if (!fields || fields->count < first_guest || (fields->count - first_guest) % 3 ||
            fields->values[0] != host.scope || fields->values[1] != host.map || fields->values[2] != local.name)
            return;

        std::array<bool, observation::host_roster_limit> sprinting{};
        for (std::size_t index = first_guest; index < fields->count; index += 3)
        {
            const auto& values = fields->values;
            if (values[index + 2] != "0" && values[index + 2] != "1") return;
            const auto guest = std::ranges::find_if(guests, [&](const auto& member) {
                return member.character == values[index] && member.pawn_name == values[index + 1];
            });
            if (guest != guests.end()) sprinting[guest - guests.begin()] = values[index + 2] == "1";
        }

        bool retry = false;
        for (std::size_t seat = 0; seat < guests.size(); ++seat)
        {
            const auto& guest = guests[seat];
            if (!silverfish::native_guest_movement::apply_resident_sprint(
                    guest.pawn, guest.save, local.save, sprinting[seat]))
                retry = true;
        }
        if (retry)
        {
            std::lock_guard lock(mutex);
            if (attached && guest_sprint_frame.fields.empty()) guest_sprint_frame = std::move(pending);
        }
    }

    std::string append_resident_host_party(std::string& frame, silverfish::native_host_resume::OrdinaryObservation& host)
    {
        namespace guests = silverfish::native_host_guest_save;
        namespace health = silverfish::native_guest_health;
        auto& connection = *host.connection;
        if (connection.pawns.empty())
        {
            health::retire_resident_host_vitals();
            clear_resident_party();
            return {};
        }
        const auto& local = connection.pawns.front();
        const auto live = guests::live_guests(*host.roster, local.save, host.scope);
        ResidentDamageGuests peers;
        if (live.size() > peers.size())
        {
            health::retire_resident_host_vitals();
            clear_resident_party();
            return {};
        }
        project_resident_guest_sprints(host, live);
        const auto resident = resident_damage_host(host);
        const auto members = resident_damage_guests(peers, live);
        const auto visit = death::observe_resident_host(resident, members);
        if (!visit)
        {
            health::retire_resident_host_vitals();
            clear_resident_party();
            return {};
        }
        health::append_resident_host_vitals(frame, connection, live);
        silverfish::native_player_callouts::observe_host(connection, live, host.scope);
        silverfish::native_player_callouts::append_status(frame);
        silverfish::native_guest_hurt::append_host(frame, connection.world);
        if (!resident.intercept_fatal) return {};
        std::array<RC::Unreal::AActor*, observation::host_roster_limit + 1> pawns;
        pawns[0] = local.actor;
        std::ranges::transform(live, pawns.begin() + 1, &guests::LiveGuest::pawn);
        const auto admitted = std::span{pawns}.first(live.size() + 1);
        const auto scope_serial = std::to_string(*visit);
        frame.append("native-resident-party-visit\t").append(scope_serial).append("\nnative-resident-wipe\t1\n");
        static RC::Unreal::FWeakObjectPtr named_save;
        static BridgeClock::time_point name_refresh{};
        static std::string host_name;
        const auto now = BridgeClock::now();
        if (named_save.Get() != local.save || now >= name_refresh)
        {
            named_save = local.save;
            name_refresh = now + std::chrono::seconds{2};
            host_name = silverfish::native_stock_guest_profile::character_name(local.save).value_or("");
        }
        if (!host_name.empty()) append_loot_columns(frame, {"native-resident-party-host-name", host_name});
        party_view::maintain(connection.world, admitted);
        party_view::observe_markers(connection, admitted);
        const auto append_casualty = [&](RC::Unreal::AActor* pawn, std::string_view name) {
            if (!party_view::downed(connection.world, pawn)) return;
            if (const auto id = resident_steps::player_id(connection.world, pawn))
                append_loot_columns(frame, {"native-resident-party-casualty", name, std::to_string(*id)});
        };
        append_casualty(local.actor, local.name);
        for (const auto& guest : live) append_casualty(guest.pawn, guest.pawn_name);
        silverfish::native_kill_volume::append_resident_host(frame, resident, members, *visit);
        std::erase_if(resident_party_projections, [&](const PartyProjection& prior) {
            return prior.world.Get() != connection.world || prior.scope != host.scope || prior.visit != scope_serial ||
                std::ranges::none_of(admitted, [&](auto* pawn) { return prior.pawn.Get() == pawn; });
        });
        for (std::size_t count = 0; count < admitted.size(); ++count)
        {
            const auto hit = death::pending_resident_hit(connection.world);
            if (!hit || hit->visit != *visit || hit->save_scope != host.scope) break;
            std::string row{"native-resident-party-fatal\t"};
            row.append(host.map).append("\t").append(hit->save_scope).append("\t").append(scope_serial).append("\t")
                .append(std::to_string(hit->sequence)).append("\t").append(hit->character).append("\t").append(hit->pawn)
                .push_back('\n');
            if (!silverfish::local_bridge::queue_input(std::move(row)) ||
                !death::publish_resident_hit(connection.world, *visit, hit->sequence)) break;
        }
        return scope_serial;
    }

    void publish_resident_host_presses(const silverfish::native_host_resume::OrdinaryObservation& host,
                                      std::string_view party_visit)
    {
        const auto& connection = *host.connection;
        silverfish::resident_critter::observe(connection, observation::Seat::host);
        if (!door_input::configure_resident_host_interaction(connection, host.scope)) return;
        const auto& local = connection.pawns.front();
        std::string prefix{host.scope};
        prefix.append("\t").append(host.map).append("\t").append(local.name).push_back('\t');
        publish_resident_transport(connection, local.save, host.scope, prefix);
        publish_resident_inventory_drop(connection, local.save, host.scope, "native-resident-inventory-drop-host\t" + prefix);
        for (int count = 0; count < 2; ++count)
        {
            const auto drop = silverfish::stock_enemy_drops::observe_ordinary_drop(connection.world, local.actor, local.save);
            if (!drop) break;
            using Origin = silverfish::stock_enemy_drops::OrdinaryOrigin;
            std::string row{drop->origin == Origin::buried ? "native-resident-buried-drop-host\t"
                                                           : "native-resident-enemy-drop-host\t"};
            row.append(prefix).append(std::to_string(drop->sequence)).append("\t").append(drop->body).push_back('\n');
            if (!silverfish::local_bridge::queue_input(std::move(row))) break;
            silverfish::stock_enemy_drops::consume_ordinary_drop(drop->sequence);
        }
        const bool projected = host.scope == resident_host_drop_view.scope && host.map == resident_host_drop_view.map;
        const world_loot::ResidentSeat seat{connection.world, local.actor, local.save, resident_host_drop_view.session,
            resident_host_drop_view.visit, host.map, host.scope, true};
        const auto pickup_prefix = "native-resident-world-loot-host\t" + prefix;
        if (projected)
        {
            publish_resident_drop_nearby(seat, pickup_prefix);
            publish_resident_drop_motion(seat, "native-resident-drop-motion-host\t" + prefix);
        }
        for (int count = 0; count < 8; ++count)
        {
            const auto press = door_input::peek_resident_interaction();
            if (!press || press->pawn != local.actor) break;
            if (press->host_crate)
            {
                if (press->host_crate_published) break;
                const auto crate = loot::resident_crate_press_name(connection.world, press->component, true);
                if (!crate.empty())
                {
                    std::string row{"native-resident-crate-host\t"};
                    row.append(prefix).append(std::to_string(press->sequence)).push_back('\t');
                    append_status_field(row, crate);
                    row.push_back('\n');
                    if (silverfish::local_bridge::queue_input(std::move(row)))
                        door_input::mark_resident_host_crate_published(press->sequence);
                    // Keep the exact head until its scoped command can consume it.
                    break;
                }
            }
            else if (press->broker_station)
            {
                if (auto* station = silverfish::native_broker_input::resident_station(connection.world, press->component))
                {
                    std::string row{"native-resident-broker-host\t"};
                    row.append(host.scope).append("\t").append(host.map).append("\t").append(local.name)
                        .append("\t").append(std::to_string(press->sequence)).push_back('\t');
                    append_status_field(row, RC::to_utf8_string(station->GetFullName()));
                    row.push_back('\n');
                    if (!silverfish::local_bridge::queue_input(std::move(row))) break;
                }
            }
            else if (press->placed_loose_pickup)
            {
                std::string row{"native-resident-placed-pickup-host\t"};
                row.append(host.scope).append("\t").append(host.map).append("\t").append(local.name).push_back('\t');
                if (!publish_placed_pickup_press(connection.world, *press, std::move(row))) break;
            }
            else if (projected && !press->revive_player)
            {
                if (const auto pickup = world_loot::resident_pickup(seat, *press))
                    if (!publish_resident_drop_pickup(*pickup, pickup_prefix)) break;
            }
            else if (press->revive_player && !party_visit.empty())
            {
                std::string row{"native-resident-party-revive-input\t"};
                row.append(host.map).append("\t").append(host.scope).append("\t").append(party_visit).append("\t")
                    .append(std::to_string(press->sequence)).append("\t").append(local.name).append("\t")
                    .append(std::to_string(*press->revive_player)).append("\t")
                    .append(std::to_string(press->revive_injury)).push_back('\n');
                if (!silverfish::local_bridge::queue_input(std::move(row))) break;
            }
            if (!door_input::consume_resident_interaction(press->sequence)) break;
        }
    }

    std::optional<party_view::Target> resident_party_host_target(RC::Unreal::UWorld* world,
        std::string_view area, std::string_view scope, std::string_view visit, std::string_view owner, std::string_view pawn)
    {
        namespace host = silverfish::native_host_resume;
        namespace guests = silverfish::native_host_guest_save;
        const auto observed = host::observe_ordinary(world, std::nullopt);
        if (!observed || observed->phase != observation::Phase::hosting || observed->map != area || observed->scope != scope ||
            !observed->roster || !observed->connection || observed->connection->pawns.empty()) return {};
        const auto& connection = *observed->connection;
        const auto& local = connection.pawns.front();
        if (owner == "host")
        {
            if (local.name != pawn) return {};
            return party_view::Target{world, connection.driver, nullptr, local.actor, connection.controller,
                local.save, local.save, scope, visit, area, party_view::Seat::host};
        }
        auto* detached = guests::find_live(*observed->roster, local.save, scope, owner, pawn);
        const auto member = std::ranges::find(observed->roster->guests, pawn, &observation::RosterMember::pawn_name);
        if (!detached || member == observed->roster->guests.end()) return {};
        return party_view::Target{world, connection.driver, nullptr, member->pawn, member->controller,
            detached, local.save, scope, visit, area, party_view::Seat::host_guest};
    }

    std::optional<party_view::Target> resident_party_guest_target(RC::Unreal::UWorld* world,
        std::string_view session, std::string_view visit, std::string_view area, std::string_view scope, std::string_view pawn)
    {
        namespace guest = silverfish::native_guest_join;
        if (!guest::ordinary_visit_matches(world, session, visit, area, scope)) return {};
        const auto seat = guest::clock_seat(world, visit, area);
        if (!seat || !seat->pawn || RC::to_utf8_string(seat->pawn->GetFullName()) != pawn ||
            !silverfish::native_guest_item::inventory_bootstrap_ready(seat->save)) return {};
        return party_view::Target{world, seat->driver, seat->connection, seat->pawn, seat->controller,
            seat->save, nullptr, scope, visit, area, party_view::Seat::guest};
    }

    struct PlacedPickupReceipt
    {
        RC::Unreal::FWeakObjectPtr world, stock;
        std::string scope, owner, pawn, operation, source, class_path;
        escrow::ClaimResult result;
        int respawn_mode{};
        std::int64_t status_sequence{};
        std::string quest;
        bool auto_equip{};
    };

    thread_local std::deque<PlacedPickupReceipt> placed_pickup_receipts;

    escrow::ClaimResult settle_placed_pickup(RC::Unreal::UWorld* world, std::span<const std::string_view> fields,
                                            int& respawn_mode, std::int64_t& sequence, std::string& quest)
    {
        namespace host = silverfish::native_host_resume;
        namespace guests = silverfish::native_host_guest_save;
        const auto scope = fields[2], map = fields[3], owner = fields[4], pawn = fields[5];
        const auto operation = fields[6], source = fields[7], class_path = fields[8];
        const bool auto_equip = fields.size() == 10;
        const auto observed = host::observe_ordinary(world, std::nullopt);
        if (!observed || observed->phase != observation::Phase::hosting || observed->map != map ||
            observed->scope != scope || !observed->roster || !observed->connection ||
            observed->connection->pawns.empty() || !native_scope_id(operation))
            return {false, "native_placed_pickup_scope_changed"};
        const auto& local = observed->connection->pawns.front();
        const auto& roster = *observed->roster;
        std::erase_if(placed_pickup_receipts, [&](const auto& old) {
            return old.world.Get() != world || old.stock.Get() != local.save || old.scope != scope;
        });
        if (const auto prior = std::ranges::find_if(placed_pickup_receipts, [&](const auto& receipt) {
                return receipt.owner == owner && receipt.operation == operation;
            }); prior != placed_pickup_receipts.end())
        {
            if (prior->source == source && prior->class_path == class_path && prior->pawn == pawn && prior->auto_equip == auto_equip)
            {
                respawn_mode = prior->respawn_mode;
                sequence = prior->status_sequence;
                quest = prior->quest;
                return prior->result;
            }
            return {false, "native_placed_pickup_operation_conflict"};
        }
        auto* claimant = local.actor;
        auto* save = local.save;
        if (owner == "host")
        {
            if (local.name != pawn) return {false, "native_placed_pickup_scope_changed"};
        }
        else
        {
            const auto member = std::ranges::find(roster.guests, pawn, &observation::RosterMember::pawn_name);
            save = guests::find_live(roster, local.save, scope, owner, pawn);
            if (!save || member == roster.guests.end()) return {false, "native_placed_pickup_scope_changed"};
            claimant = member->pawn;
            const auto kept = guests::retain(roster, local.save, scope, owner, pawn);
            if (!kept.accepted) return {false, "native_placed_pickup_retention_unavailable"};
        }
        if (party_view::downed(world, claimant)) return {false, "native_placed_pickup_owner_downed"};
        if (placed_pickup_receipts.size() >= 64) placed_pickup_receipts.pop_front();
        auto& receipt = placed_pickup_receipts.emplace_back(PlacedPickupReceipt{world, local.save,
            std::string{scope}, std::string{owner}, std::string{pawn}, std::string{operation},
            std::string{source}, std::string{class_path}, {}});
        const bool critter = silverfish::resident_critter::source(source);
        const bool mushroom = source.starts_with("mushroom:");
        escrow::ClaimResult claimed;
        if (mushroom) claimed = silverfish::resident_mushrooms::claim(world, claimant, save, local.save, source, class_path);
        else if (critter) claimed = silverfish::resident_critter::claim(world, claimant, save, local.save, source, class_path,
            escrow::claim_placed_stock_defaults);
        else claimed = placed_pickup::claim_resident(world, claimant, save, local.save, source, class_path, respawn_mode, quest, auto_equip);
        if ((mushroom || critter) && claimed.accepted) respawn_mode = 0;
        if (!claimed.accepted && !claimed.status.starts_with("mutation_unverified_"))
        {
            placed_pickup_receipts.pop_back();
            if (!mushroom && !critter && owner == "host") placed_pickup::restore_resident(world, source, class_path);
            return claimed;
        }
        receipt.result = std::move(claimed);
        receipt.respawn_mode = respawn_mode;
        receipt.status_sequence = sequence;
        receipt.quest = quest;
        receipt.auto_equip = auto_equip;
        if (auto_equip && owner == "host" && receipt.result.accepted && receipt.result.inventory)
            silverfish::native_guest_item::auto_equip_received_pickup(world, claimant, save,
                receipt.result.inventory_guid, false, receipt.result.amount > 0);
        return receipt.result;
    }

    std::string_view present_placed_pickup(RC::Unreal::UWorld* world,
        std::span<const std::string_view> fields, std::string_view& error, std::uint32_t& lease)
    {
        namespace items = silverfish::native_guest_item;
        const auto session = fields[2], visit = fields[3], scope = fields[4], area = fields[5], pawn = fields[6];
        const auto source = fields[7], class_path = fields[8], verb = fields[9];
        if (verb == "retire-streamed-host" || verb == "retire-quest-host")
        {
            const bool quest = verb == "retire-quest-host";
            error = quest ? "native_quest_placement_scope_changed" : "native_placed_pickup_scope_changed";
            if (!native_scope_id(session) || !native_scope_id(visit) || !native_scope_id(scope)) return "error";
            const auto target = resident_party_host_target(world, area, scope, visit, "host", pawn);
            if (!target) return "error";
            if (quest)
            {
                error = placed_pickup::present_resident_authored_quest(world, target->pawn, scope, source, class_path,
                    fields[10], true, nullptr);
                return error == "retired" ? "retired" : "error";
            }
            error = "native_placed_pickup_visibility_unavailable";
            return placed_pickup::retire_resident_streamed(world, source, class_path) ? "retired" : "error";
        }
        const auto target = resident_party_guest_target(world, session, visit, area, scope, pawn);
        const bool quest_view = verb == "place-quest" || verb == "clear-quest";
        error = quest_view ? "native_quest_placement_scope_changed" : "native_placed_pickup_scope_changed";
        if (!target) return "error";
        error = "native_placed_pickup_visibility_unavailable";
        const bool critter = silverfish::resident_critter::source(source);
        if (verb == "clear-quest")
        {
            error = placed_pickup::present_resident_authored_quest(world, target->pawn, visit, source, class_path,
                fields[10], false, nullptr);
            return error == "cleared" ? "cleared" : "error";
        }
        if (verb == "place" || verb == "place-quest")
        {
            auto pose_text = fields[quest_view ? 11 : 10];
            std::array<double, 9> pose{};
            for (std::size_t index = 0; index < pose.size(); ++index)
            {
                const auto comma = pose_text.find(',');
                const auto value = title_number<double>(pose_text.substr(0, comma));
                if (!value || (comma == pose_text.npos) != (index + 1 == pose.size()))
                {
                    error = quest_view ? "native_quest_placement_transform_unqualified" : "native_placed_pickup_bad_transform";
                    return "error";
                }
                pose[index] = *value;
                if (comma != pose_text.npos) pose_text.remove_prefix(comma + 1);
            }
            if (quest_view)
            {
                error = placed_pickup::present_resident_authored_quest(world, target->pawn, visit, source, class_path,
                    fields[10], false, &pose, &lease);
                return error == "placed" ? "placed" : "error";
            }
            return placed_pickup::project_resident_quest_placement(world, target->pawn, visit,
                source, class_path, pose) ? "placed" : "error";
        }
        const auto retire = [&] {
            return critter ? silverfish::resident_critter::retire(world, source, class_path)
                : placed_pickup::retire_resident(world, source, class_path);
        };
        if (verb == "restore")
            return (critter ? silverfish::resident_critter::restore(world, source, class_path)
                : placed_pickup::restore_resident(world, source, class_path)) ? "restored" : "error";
        if (verb == "retire")
            return retire() ? "retired" : "error";
        if (verb == "replenish")
            return placed_pickup::replenish_resident_streamed(world, source, class_path) ? "replenished" : "error";
        const auto before = title_number<int>(fields[12]);
        if (fields[12] != "-" && (!before || *before <= 0))
        {
            error = "native_placed_pickup_bad_stack";
            return "error";
        }
        const items::InventoryBootstrapVisit owner{session, visit, area, scope, pawn};
        const bool auto_equip = verb == "apply-auto" || verb == "apply-inventory-auto";
        const auto status = items::apply_ordinary_pickup(world, owner, fields[10], class_path, fields[11], before, auto_equip);
        if (status != "added" && status != "present" && status != "merged")
        {
            error = status;
            return "error";
        }
        if (auto_equip && (status == "added" || status == "merged"))
            items::auto_equip_received_pickup(world, target->pawn, target->save, fields[10], true, status == "merged");
        // The world projection may have retired the actor before this row arrives.
        return (verb == "apply-inventory" || verb == "apply-inventory-auto" || retire()) ? status : "error";
    }

    void dispatch_placed_pickup(std::int64_t ticket, NativeCommand action,
        std::span<const std::string_view> fields, std::string_view snapshot, RC::Unreal::UEngine* engine)
    {
        const bool claiming = action == NativeCommand::resident_placed_claim;
        const bool renewing = !claiming && fields.size() == 11 && fields[7] == "-" && fields[8] == "-" &&
            fields[9] == "renew-quests";
        const bool valid = claiming ? (fields.size() == 9 || (fields.size() == 10 && fields[9] == "auto")) :
            (fields.size() == 10 && (fields[9] == "retire" || fields[9] == "restore" || fields[9] == "replenish" ||
                                    fields[9] == "retire-streamed-host")) ||
            renewing || (fields.size() == 11 && (fields[9] == "place" || fields[9] == "clear-quest" ||
                fields[9] == "retire-quest-host")) ||
            (fields.size() == 12 && fields[9] == "place-quest") ||
            (fields.size() == 13 && (fields[9] == "apply" || fields[9] == "apply-inventory" ||
                                    fields[9] == "apply-auto" || fields[9] == "apply-inventory-auto"));
        if (!claim_native_command(ticket, action, valid)) return;
        auto* world = silverfish::native_title_startup::command_world(engine);
        std::string output;
        std::string_view error, status = "error";
        escrow::ClaimResult result{};
        int respawn_mode{};
        std::string quest;
        std::uint32_t lease{};
        std::vector<std::uint32_t> renewed;
        auto sequence = resident_status_sequence(snapshot);
        if (!world || (claiming && sequence <= 0)) error = "native_placed_pickup_scope_changed";
        else if (claiming)
        {
            result = settle_placed_pickup(world, fields, respawn_mode, sequence, quest);
            if (result.accepted && result.inventory)
                status = result.amount ? "merged" : "claimed";
            else if (result.accepted && result.status == "cash_credited")
                status = "cash_credited";
            else error = result.status;
        }
        else if (renewing)
        {
            error = "native_quest_placement_scope_changed";
            if (const auto target = resident_party_guest_target(world, fields[2], fields[3], fields[5], fields[4], fields[6]))
            {
                error = "native_quest_placement_leases_unqualified";
                std::vector<std::uint32_t> leases;
                auto raw = fields[10];
                bool valid_leases = false;
                while (leases.size() < 32)
                {
                    const auto comma = raw.find(',');
                    const auto token = title_number<std::uint32_t>(raw.substr(0, comma));
                    if (!token || !*token || (!leases.empty() && *token <= leases.back())) break;
                    leases.push_back(*token);
                    if (comma == raw.npos)
                    {
                        valid_leases = true;
                        break;
                    }
                    raw.remove_prefix(comma + 1);
                }
                if (valid_leases)
                {
                    error = "native_quest_placement_scope_changed";
                    if (auto result = placed_pickup::renew_resident_authored_quests(world, target->pawn, fields[3], leases))
                    {
                        renewed = std::move(*result);
                        status = "renewed";
                    }
                }
            }
        }
        else status = present_placed_pickup(world, fields, error, lease);
        append_loot_columns(output, {"native-resident-placed-pickup-reply", "1", fields[0], fields[1],
            status, status == "error" ? error : "-"});
        if (claiming && status == "cash_credited")
        {
            append_loot_columns(output, {"cash", std::to_string(respawn_mode), std::to_string(result.amount),
                std::to_string(result.before), std::to_string(result.after), std::to_string(sequence)});
        }
        else if (claiming && result.inventory)
        {
            append_loot_columns(output, {"item", result.inventory->guid, std::to_string(respawn_mode), result.inventory->text});
            if (status == "merged")
                append_loot_columns(output, {"merge", std::to_string(result.amount), std::to_string(result.before),
                    std::to_string(result.after)});
            if (!quest.empty()) append_loot_columns(output, {"quest", quest});
        }
        else if (lease || status == "renewed")
        {
            std::string text;
            if (lease) text = std::to_string(lease);
            for (const auto token : renewed)
            {
                if (!text.empty()) text.push_back(',');
                text.append(std::to_string(token));
            }
            append_loot_columns(output, {"leases", text});
        }
        publish_reply_frame(ticket, std::make_shared<const std::string>(std::move(output)));
    }

    void dispatch_placed_respawns(std::int64_t ticket, NativeCommand action,
        std::span<const std::string_view> fields, RC::Unreal::UEngine* engine)
    {
        if (!claim_native_command(ticket, action, fields.size() == 6)) return;
        namespace frame_timing = silverfish::steam_frame_timing;
        const frame_timing::WorkTimer timing{frame_timing::Work::placed_respawn_probe};
        auto* world = silverfish::native_title_startup::command_world(engine);
        const auto known = unsigned_field(fields[5]);
        std::optional<placed_pickup::StockRespawnFrame> frame;
        if (world && known && *known >= 0 && native_scope_id(fields[2]))
        {
            const auto host = silverfish::native_host_resume::observe_ordinary(world, std::nullopt);
            if (host && host->phase == observation::Phase::hosting && host->map == fields[3] &&
                host->scope == fields[2] && host->connection && !host->connection->pawns.empty())
            {
                const auto& pawn = host->connection->pawns.front();
                if (pawn.name == fields[4])
                    frame = placed_pickup::resident_stock_respawns(world, pawn.actor, pawn.save, static_cast<std::uint64_t>(*known));
            }
        }
        std::string output;
        append_loot_columns(output, {"native-resident-placed-respawns-reply", "1", fields[0], fields[1],
            fields[2], fields[3], fields[4], frame.has_value() ? "accepted" : "error",
            frame ? std::to_string(frame->revision) : "native_placed_respawn_scope_unavailable"});
        if (frame)
            for (const auto& row : frame->rows)
                append_loot_columns(output, {"stock", row.source, row.class_path, row.available ? "available" : "hidden"});
        publish_reply_frame(ticket, std::make_shared<const std::string>(std::move(output)));
    }

    std::string_view apply_resident_party(const party_view::Target& target, std::uint64_t visit,
        std::int64_t sequence, party_view::State state, double health)
    {
        std::erase_if(resident_party_projections, [&](const PartyProjection& old) {
            return !old.pawn.Get() || !old.save.Get() || old.world.Get() != target.world ||
                (old.pawn.Get() == target.pawn && !old.matches(target));
        });
        const auto prior = std::ranges::find_if(resident_party_projections,
            [&](const PartyProjection& item) { return item.matches(target); });
        if (prior != resident_party_projections.end())
        {
            if (sequence < prior->sequence || (sequence == prior->sequence && prior->state == party_view::State::standing &&
                    state == party_view::State::downed)) return "native_party_projection_superseded";
            if (sequence == prior->sequence && state == prior->state) return {};
        }
        if (visit && !death::resident_hit_matches(target.world, target.pawn, target.save, visit, sequence))
            return "native_party_fatal_scope_unavailable";
        if (prior == resident_party_projections.end() && resident_party_projections.size() >= observation::host_roster_limit + 1)
            return "native_party_projection_capacity";
        const auto outcome = party_view::project(target, state, health, sequence);
        if (!outcome.view || outcome.view->state != state)
            return outcome.reason.empty() ? "native_party_projection_unverified" : outcome.reason;
        if (visit && state == party_view::State::standing &&
            (!outcome.view->revived || !death::rearm_resident(target.world, target.pawn, target.save, visit, sequence)))
            return "native_party_rearm_unverified";
        PartyProjection receipt{target.world, target.pawn, target.save, std::string{target.scope},
            std::string{target.visit}, sequence, state};
        if (prior != resident_party_projections.end()) *prior = std::move(receipt);
        else resident_party_projections.push_back(std::move(receipt));
        return {};
    }

    bool resident_wipe_blocks_casualty_carry(const party_view::Target& target);

    void dispatch_resident_party(std::int64_t ticket, NativeCommand action,
        std::span<const std::string_view> fields, RC::Unreal::UEngine* engine)
    {
        const bool markers = action == NativeCommand::resident_party_markers;
        if (!claim_native_command(ticket, action, fields.size() == (markers ? 8 : party_projection_fields))) return;
        const auto respond = [&](std::string_view error, std::uint64_t carried = 0) {
            std::string reply;
            const auto value = carried ? std::to_string(carried) : std::string{"-"};
            append_loot_columns(reply, {"native-resident-party-reply", "1", fields[0], fields[1],
                error.empty() ? "applied" : "error", error.empty() ? std::string_view{value} : error});
            publish_reply_frame(ticket, std::make_shared<const std::string>(std::move(reply)));
        };
        auto* world = silverfish::native_title_startup::command_world(engine);
        if (markers)
        {
            const auto target = resident_party_guest_target(world, fields[2], fields[3], fields[4], fields[5], fields[6]);
            if (!resident_party_enabled() || !target) return respond("native_party_marker_scope_unavailable");
            std::array<party_view::Casualty, party_view::marker_limit> players{};
            std::size_t count{};
            auto ids = fields[7];
            if (ids != "-")
            {
                for (;;)
                {
                    const auto delimiter = ids.find(',');
                    const auto pair = ids.substr(0, delimiter);
                    const auto colon = pair.find(':');
                    const auto player = title_number<int>(pair.substr(0, colon));
                    const auto injury = colon == pair.npos ? std::nullopt :
                        title_number<std::uint64_t>(pair.substr(colon + 1));
                    const auto existing = std::span{players}.first(count);
                    if (!player || *player < 0 || !injury || !*injury || *injury >= (1ULL << 53) ||
                        count == players.size() ||
                        std::ranges::find(existing, *player, &party_view::Casualty::player) != existing.end())
                        return respond("native_party_marker_arguments");
                    players[count++] = {*player, *injury};
                    if (delimiter == ids.npos) break;
                    ids.remove_prefix(delimiter + 1);
                }
            }
            return respond(party_view::lease_guest_markers(*target, std::span{players}.first(count)) ?
                std::string_view{} : "native_party_marker_scope_unavailable");
        }
        const bool host = action == NativeCommand::resident_party_host;
        const auto sequence = unsigned_field(fields[7]);
        const auto visit = host ? unsigned_field(fields[4]) : std::optional<std::int64_t>{0};
        const auto health = title_number<double>(fields[9]);
        const bool carry = fields[8] == "carry";
        const bool downed = carry || fields[8] == "downed";
        if (!resident_party_enabled() || !world || !sequence ||
            (carry ? (!host || fields[7] != "0" || fields[9] != "0") : (*sequence <= 0 || *sequence >= (1ll << 53))) ||
            !visit || (host && (*visit <= 0 || *visit >= (1ll << 53))) || (!downed && fields[8] != "standing") ||
            !health || !std::isfinite(*health) || *health < 0. || *health > 1.e6 || downed != (*health == 0.))
            return respond("native_party_projection_arguments");
        const auto target = host ? resident_party_host_target(world, fields[2], fields[3], fields[4], fields[5], fields[6]) :
            resident_party_guest_target(world, fields[2], fields[3], fields[4], fields[5], fields[6]);
        if (!target) return respond("native_party_projection_scope_unavailable");
        if (carry)
        {
            if (resident_wipe_blocks_casualty_carry(*target)) return respond("native_party_carry_during_wipe");
            const auto carried = death::carry_resident_casualty(world, target->pawn, target->save, *visit, fields[5]);
            if (!carried) return respond("native_party_carry_scope_unavailable");
            const auto error = apply_resident_party(*target, *visit, *carried, party_view::State::downed, *health);
            if (!error.empty()) return respond(error);
            if (!death::restore_carried_resident_health(world, target->pawn, target->save, *visit, *carried))
                return respond("native_party_carry_health_unverified");
            return respond({}, *carried);
        }
        respond(apply_resident_party(*target, static_cast<std::uint64_t>(*visit), *sequence,
            downed ? party_view::State::downed : party_view::State::standing, *health));
    }

    void dispatch_resident_hurt(std::int64_t ticket, NativeCommand action,
        std::span<const std::string_view> fields, RC::Unreal::UEngine* engine)
    {
        if (!claim_native_command(ticket, action, fields.size() == 14)) return;
        auto* world = silverfish::native_title_startup::command_world(engine);
        const auto serial = unsigned_field(fields[7]);
        const auto amount = title_number<double>(fields[8]);
        const auto direction = parse_prop_axes(fields.subspan(9, 3).first<3>(), 1.e9);
        const auto mask = title_number<unsigned>(fields[12]);
        std::string_view status = "native_hurt_victim_scope_changed";
        if (world && serial && *serial > 0 && amount && direction && mask && (fields[13] == "0" || fields[13] == "1"))
            if (const auto target = resident_party_guest_target(world, fields[2], fields[3], fields[4], fields[5], fields[6]))
                status = silverfish::native_guest_hurt::play(world, target->pawn, target->save, fields[2], fields[3],
                    {static_cast<std::uint64_t>(*serial), *amount, *direction, *mask, fields[13] == "1"});
        const bool accepted = status == "guest hurt feedback played" || status == "guest hurt feedback already played";
        std::string reply;
        append_loot_columns(reply, {"native-resident-hurt-reply", "1", fields[0], fields[7],
            accepted ? "accepted" : "error", status});
        publish_reply_frame(ticket, std::make_shared<const std::string>(std::move(reply)));
    }

#include "resident_wipe_bridge.cpp.inc"

    bool resident_wipe_blocks_casualty_carry(const party_view::Target& target)
    {
        return resident_wipe && resident_wipe->scope == target.scope;
    }

#include "resident_bag_bridge.cpp.inc"

    void dispatch_resident_escape(std::int64_t ticket, NativeCommand action,
        std::span<const std::string_view> fields, RC::Unreal::UEngine* engine)
    {
        if (!claim_native_command(ticket, action, fields.size() == 7)) return;
        namespace guest = silverfish::native_guest_join;
        auto* world = silverfish::native_title_startup::command_world(engine);
        std::string_view status = "escape_scope_unavailable";
        if (world && observation::world_package(world) == fields[4])
        {
            const auto seat = guest::observe_ordinary(world, std::nullopt);
            if (seat && seat->phase == observation::Phase::connected && seat->connection &&
                !seat->connection->pawns.empty() && seat->connection->pawns.front().name == fields[5])
                if (const auto visit = guest::ordinary_visit(*seat->connection); visit &&
                    std::array{visit->session, visit->visit, visit->map, visit->scope} ==
                        std::array{fields[2], fields[3], fields[4], fields[6]})
                    status = silverfish::campaign_escape::show(seat->connection->controller);
        }
        std::string reply;
        append_loot_columns(reply, {"native-resident-escape-reply", "1", fields[0], fields[2], fields[3],
            fields[4], fields[5], fields[6], status.empty() ? "shown" : status});
        publish_reply_frame(ticket, std::make_shared<const std::string>(std::move(reply)));
    }

    void dispatch_resident_wallet(std::int64_t ticket, NativeCommand action,
        std::span<const std::string_view> fields, RC::Unreal::UEngine* engine)
    {
        namespace guest = silverfish::native_guest_join;
        namespace saves = silverfish::native_host_guest_save;
        const bool projecting = action == NativeCommand::resident_wallet_sync;
        if (!claim_native_command(ticket, action, projecting ? fields.size() == 11 || fields.size() == 12 : fields.size() == 9))
            return;
        auto* world = silverfish::native_title_startup::command_world(engine);
        const auto area = observation::world_package(world);
        std::string_view status = "resident_wallet_scope_unavailable";
        std::string reply;
        if (projecting)
        {
            const auto cash = title_number<int>(fields[8]);
            const auto sequence = title_number<std::int64_t>(fields[9]);
            const auto total = title_number<std::int64_t>(fields[10]);
            const auto debt = fields.size() == 12 ? title_number<int>(fields[11]) : std::nullopt;
            if (world && area == fields[4] && cash && sequence && total && (fields.size() == 11 || debt))
            {
                const auto seat = guest::observe_ordinary(world, std::nullopt);
                if (seat && seat->phase == observation::Phase::connected && seat->connection &&
                    !seat->connection->pawns.empty() && seat->connection->pawns.front().name == fields[5])
                {
                    if (const auto visit = guest::ordinary_visit(*seat->connection); visit &&
                        std::array{visit->session, visit->visit, visit->map, visit->scope} ==
                            std::array{fields[2], fields[3], fields[4], fields[6]})
                        status = resident_wallet_state.sync_guest(visit->save, visit->session, visit->scope, fields[7],
                            *cash, wallets::Counters{*sequence, *total}, debt);
                }
            }
            append_loot_columns(reply, {"native-resident-wallet-reply", "1", fields[0], fields[1], fields[2], fields[3],
                fields[4], fields[5], fields[6], fields[7], status.empty() ? "accepted" : "error", status});
        }
        else
        {
            wallets::HostReportResult result{status, {}, 0};
            const auto sequence = title_number<std::int64_t>(fields[7]);
            const auto total = title_number<std::int64_t>(fields[8]);
            if (world && area == fields[2] && sequence && total && native_scope_id(fields[5]))
            {
                const auto host = silverfish::native_host_resume::observe_ordinary(world, std::nullopt);
                if (host && host->phase == observation::Phase::hosting && host->roster &&
                    host->connection && !host->connection->pawns.empty())
                {
                    auto* canonical = host->connection->pawns.front().save;
                    if (saves::find_live(*host->roster, canonical, host->scope, fields[4], fields[3]))
                    {
                        std::string owner{fields[4]};
                        std::erase(owner, '-');
                        result = resident_wallet_state.apply_host_report(canonical, fields[5], owner, fields[6],
                            wallets::Counters{*sequence, *total});
                    }
                }
            }
            append_loot_columns(reply, {"native-resident-wallet-reply", "1", fields[0], fields[1], fields[2], fields[3],
                fields[4], fields[5], fields[6], result.error.empty() ? "accepted" : "error", result.error,
                std::to_string(result.accepted.sequence), std::to_string(result.accepted.total), std::to_string(result.cash),
                std::to_string(native_resident_sequence)});
        }
        publish_reply_frame(ticket, std::make_shared<const std::string>(std::move(reply)));
    }

    template <typename Row, typename ParseKey>
    std::optional<std::vector<Row>> parse_reputation_rows(std::string_view text, ParseKey parse_key)
    {
        std::vector<Row> rows;
        if (text == "-") return rows;
        do
        {
            const auto comma = text.find(',');
            const auto row = text.substr(0, comma);
            const auto colon = row.find(':');
            if (colon == row.npos || rows.size() >= reputation::max_flags) return {};
            auto key = parse_key(row.substr(0, colon));
            const auto points = title_number<std::int32_t>(row.substr(colon + 1));
            if (!key || !points) return {};
            rows.push_back({std::move(*key), *points});
            if (comma == text.npos) return rows;
            text.remove_prefix(comma + 1);
        } while (!text.empty());
        return {};
    }

    void dispatch_resident_reputation(std::int64_t ticket, std::span<const std::string_view> fields,
        RC::Unreal::UEngine* engine, const std::shared_ptr<const std::string>& body)
    {
        constexpr auto action = NativeCommand::resident_reputation_project;
        if (!claim_native_command(ticket, action, fields.size() == 7 && body)) return;
        namespace guest = silverfish::native_guest_join;
        std::string_view error = "stock_reputation_visit_unavailable";
        auto* world = silverfish::native_title_startup::command_world(engine);
        if (world && observation::world_package(world) == fields[4])
        {
            const auto seat = guest::observe_ordinary(world, std::nullopt);
            if (seat && seat->phase == observation::Phase::connected && seat->connection &&
                !seat->connection->pawns.empty() && seat->connection->pawns.front().name == fields[5])
            {
                const auto visit = guest::ordinary_visit(*seat->connection);
                if (visit && std::array{visit->session, visit->visit, visit->map, visit->scope} ==
                    std::array{fields[2], fields[3], fields[4], fields[6]})
                {
                    error = "stock_reputation_snapshot_invalid";
                    const std::string_view rows = *body;
                    const auto separator = rows.find('\n');
                    if (separator != rows.npos && separator != rows.size() - 1 &&
                        rows.find('\n', separator + 1) == rows.size() - 1)
                    {
                        auto flags = parse_reputation_rows<reputation::Flag>(rows.substr(0, separator),
                            [](std::string_view text) -> std::optional<std::string> {
                                return reputation::valid_flag_name(text) ? std::optional{std::string{text}} : std::nullopt;
                            });
                        auto bonuses = parse_reputation_rows<reputation::Bonus>(
                            rows.substr(separator + 1, rows.size() - separator - 2),
                            [](std::string_view text) -> std::optional<std::uint8_t> {
                                const auto number = title_number<unsigned>(text);
                                if (!number || *number > 255) return {};
                                return static_cast<std::uint8_t>(*number);
                            });
                        if (flags && bonuses)
                        {
                            const auto result = reputation::apply_guest(world, seat->connection->pawns.front().actor,
                                visit->save, visit->session, visit->visit, visit->map, visit->scope, *flags, *bonuses);
                            error = result.outcome == reputation::Outcome::applied ||
                                result.outcome == reputation::Outcome::unchanged ? std::string_view{} : result.reason;
                        }
                    }
                }
            }
        }
        std::string reply;
        append_loot_columns(reply, {"native-resident-reputation-reply", "1", fields[0], fields[2],
            fields[3], fields[4], fields[5], fields[6], error.empty() ? "accepted" : "error", error.empty() ? "-" : error});
        publish_reply_frame(ticket, std::make_shared<const std::string>(std::move(reply)));
    }

    void dispatch_resident_shop_item(std::int64_t ticket, NativeCommand action,
        std::span<const std::string_view> fields, RC::Unreal::UEngine* engine)
    {
        namespace items = silverfish::native_guest_item;
        if (!claim_native_command(ticket, action, shop_item_field_count(fields))) return;
        auto* world = silverfish::native_title_startup::command_world(engine);
        const items::InventoryBootstrapVisit visit{fields[2], fields[3], fields[4], fields[5], fields[6]};
        const auto kind = fields[7];
        const auto guid = fields[8];
        const auto item_class = fields[9];
        const auto quantity = title_number<int>(fields[10]);
        std::string_view status = "native_shop_item_refused_arguments";
        if (world && quantity && *quantity > 0)
        {
            if (kind == "restore-ammo")
                status = items::rollback_take_ammo_ordinary(world, visit, guid, item_class, *quantity, fields[11], fields[12]);
            else if (const auto ammo = title_number<int>(fields[11]); ammo)
            {
                if (kind == "remove" || kind == "reduce")
                    status = items::apply_ordinary_shop_transfer(world, visit, guid, item_class, *quantity, *ammo,
                        kind == "reduce" ? fields[12] : std::string_view{});
                else
                {
                    const auto result = items::apply_ordinary_pickup(world, visit, guid, item_class, fields[12], {});
                    status = result == "added" || result == "present" ? std::string_view{} : result;
                }
            }
        }
        // Sealed packages grant their contents before removing the source.
        // Refresh the still-mounted backpack once after that final transfer.
        if (status.empty() && kind == "remove")
        {
            const auto guest = silverfish::native_guest_join::observe_ordinary(world, std::nullopt);
            if (guest && guest->connection && !guest->connection->pawns.empty())
            {
                const auto active = silverfish::native_guest_join::ordinary_visit(*guest->connection);
                if (active && active->session == visit.session && active->visit == visit.visit &&
                    active->map == visit.map && active->scope == visit.scope &&
                    guest->connection->pawns.front().name == visit.pawn)
                    silverfish::native_inventory_view::refresh_ordinary_pickup(*guest->connection, active->save);
            }
        }
        std::string reply;
        append_loot_columns(reply, {"native-resident-shop-item-reply", "1", fields[0], visit.session, visit.visit,
            visit.map, visit.scope, visit.pawn, kind, guid, status.empty() ? "accepted" : "error",
            status.empty() ? "-" : status});
        publish_reply_frame(ticket, std::make_shared<const std::string>(std::move(reply)));
    }

    silverfish::finite_shop::Result resident_stock_trade(const observation::Snapshot& connection,
        std::span<const std::string_view> fields)
    {
        namespace shop = silverfish::finite_shop;
        using Receipt = ResidentMutationReceipt<shop::Result>;
        static thread_local std::optional<Receipt> receipt;
        if (receipt && !receipt->belongs_to(connection)) receipt.reset();
        const auto verb = fields[1];
        if (verb == merchant_recover_action)
        {
            if (receipt && receipt->identity.front() == fields[0] &&
                std::ranges::equal(std::span{receipt->identity}.subspan(1), fields.subspan(2)))
            {
                if (!receipt->result.accepted) return receipt->result;
                if (const auto wallet = wallets::Wallet::read_balances(Receipt::save(connection)))
                {
                    auto recovered = receipt->result;
                    append_loot_columns(recovered.rows, {"wallet", std::to_string(wallet->cash)});
                    return recovered;
                }
            }
            return {false, "native_finite_shop_receipt_unavailable", {}};
        }
        const bool mutation = merchant_mutation(verb);
        if (mutation && receipt && receipt->identity.front() == fields[0])
            return {false, "native_finite_shop_command_id_reused", {}};

        const bool listing = verb == merchant_list_action, quote = verb == merchant_quote_action;
        const std::size_t required = listing ? 3 : quote ? 4 : 7;
        shop::Request request;
        if (listing) request.operation = shop::Operation::list;
        else if (quote) request.operation = shop::Operation::quote_sale;
        else if (verb == merchant_sell_action) request.operation = shop::Operation::sell;
        else if (verb == merchant_buy_quantity_action) request.operation = shop::Operation::buy_quantity;
        else request.operation = shop::Operation::buy;
        request.pawn = fields[2];
        if (fields.size() > required) request.merchant = fields[required];
        if (fields.size() > required + 1)
        {
            const auto sequence = title_number<std::uint64_t>(fields[required + 1]);
            if (!sequence || !*sequence || *sequence > silverfish::stock_trade_menu::max_sequence)
                return {false, "finite_shop_refused_trade_scope", {}};
            request.screen = *sequence;
        }
        if (!listing) request.guid = fields[3];
        if (mutation)
        {
            request.quantity = title_number<int>(fields[4]).value_or(-1);
            request.price = title_number<int>(fields[5]).value_or(-1);
            request.wallet = title_number<int>(fields[6]).value_or(-1);
        }
        auto result = shop::transact_stock(connection, request);
        // Only this bounded result survives the request. The readback above
        // never needs a live menu, a second stock quote, or another exchange.
        if (auto* canonical = Receipt::save(connection); mutation && canonical && native_scope_id(fields[0]))
            receipt = Receipt{connection.world, canonical, {fields.begin(), fields.end()}, result};
        return result;
    }

    void dispatch_resident_shop(std::int64_t ticket, NativeCommand action,
        std::span<const std::string_view> fields, RC::Unreal::UEngine* engine,
        const std::shared_ptr<const std::string>& catalog)
    {
        namespace shop = silverfish::finite_shop;
        const bool view = action == NativeCommand::resident_shop_view;
        if (!claim_native_command(ticket, action,
                view ? shop_view_field_count(fields[1], fields.size()) : merchant_field_count(fields[1], fields.size())))
            return;
        auto* world = silverfish::native_title_startup::command_world(engine);
        if (view)
        {
            auto reply = silverfish::native_shop_view::apply_ordinary(world, fields,
                catalog ? std::string_view{*catalog} : std::string_view{});
            publish_reply_frame(ticket, std::make_shared<const std::string>(std::move(reply)));
            return;
        }

        const auto area = observation::world_package(world);
        const auto host = silverfish::native_host_resume::observe_ordinary(world, std::nullopt);
        shop::Result result{false, fields[1] == merchant_recover_action ? "native_finite_shop_receipt_unavailable"
            : "finite_shop_refused_ordinary_host_scope", {}};
        namespace access = silverfish::stock_trade_menu;
        if (host && host->phase == observation::Phase::hosting && host->connection)
        {
            if (fields[1] == access::presence_action)
            {
                result = {false, "finite_shop_refused_trade_scope", {}};
                if (host->roster && area == fields[2] && host->scope == fields[4])
                {
                    const auto& guests = host->roster->guests;
                    const auto seat = std::ranges::find(guests, fields[5], &observation::RosterMember::connection_name);
                    if (seat != guests.end() && seat->pawn && seat->pawn_name == fields[3])
                    {
                        if (fields.size() == 7 && fields[6] == "release")
                        {
                            access::release_seat(*host->connection, seat->pawn);
                            result = {true, "stock trade seat released", {}};
                        }
                        else if (fields.size() == 9 && (fields[6] == "touch" || fields[6] == "close") &&
                                 (fields[7] == "shop" || fields[7] == "barter"))
                        {
                            const auto sequence = title_number<std::uint64_t>(fields[8]);
                            if (sequence && *sequence && *sequence <= access::max_sequence)
                            {
                                const auto kind = fields[7] == "shop" ? access::Kind::shop : access::Kind::barter;
                                const bool accepted = access::presence(*host->connection, seat->pawn, kind, *sequence,
                                    fields[6] == "close");
                                result = {accepted, accepted ? "stock trade presence updated" :
                                    "finite_shop_refused_trade_window_expired", {}};
                            }
                        }
                    }
                }
            }
            else result = resident_stock_trade(*host->connection, fields);
        }
        std::string reply;
        append_loot_columns(reply, {"native-finite-shop-reply", "1", fields[0], "hosting", area,
            result.accepted ? "accepted" : "error", result.message});
        reply.append(result.rows);
        if (host && host->connection && result.accepted && fields[1] != access::presence_action)
            reply.append(shop::stock_revision_rows(*host->connection));
        publish_reply_frame(ticket, std::make_shared<const std::string>(std::move(reply)));
    }

    void dispatch_native_command(RC::Unreal::UEngine* engine)
    {
        const auto queued = native_queued.load(std::memory_order_acquire);
        if (queued == NativeCommand::none || queued == NativeCommand::campaign_map_package ||
            !RC::Unreal::IsInGameThreadRaw()) return;
        std::array<char, command_limit> buffer;
        std::size_t length{};
        std::int64_t ticket{};
        NativeCommand action{};
        ResidentOwner native_owner{};
        std::shared_ptr<const std::string> typed_body;
        {
            std::unique_lock lock(mutex, std::try_to_lock);
            if (!lock || !attached || native_title_attached || state != State::queued || command.size() > buffer.size()) return;
            action = native_queued.load(std::memory_order_relaxed);
            if (action == NativeCommand::none || action == NativeCommand::campaign_map_package) return;
            length = command.size();
            std::memcpy(buffer.data(), command.data(), length);
            ticket = active_ticket;
            native_owner = native_resident_owner;
            if (action == NativeCommand::inventory_apply || action == NativeCommand::resident_shop_view ||
                action == NativeCommand::resident_barter_view || action == NativeCommand::resident_reputation_project ||
                action == NativeCommand::resident_bag_frame || action == NativeCommand::resident_bag_apply ||
                action == NativeCommand::resident_matrix_stock || action == NativeCommand::resident_avatar ||
                action == NativeCommand::resident_quest_project || action == NativeCommand::resident_board_view ||
                action == NativeCommand::resident_breakables_project)
                typed_body = typed_command_body;
        }
        std::shared_ptr<const std::string> snapshot;
        {
            std::unique_lock lock(status_mutex, std::try_to_lock);
            if (!lock) return;
            snapshot = status_frame;
        }
        const auto command_fields = parse_native_command({buffer.data(), length}, native_field_limit(action));
        if (!command_fields || !snapshot)
        {
            claim_native_command(ticket, action, false);
            return;
        }
        const std::span<const std::string_view> fields{command_fields->values.data(), command_fields->count};
        namespace frame_timing = silverfish::steam_frame_timing;
        const frame_timing::WorkTimer timing{frame_timing::Work::bridge_command};
        if (action == NativeCommand::clock) dispatch_native_clock(ticket, fields, *snapshot, engine, native_owner == ResidentOwner::guest);
        else if (action == NativeCommand::clock_fixture) dispatch_clock_fixture(ticket, fields, *snapshot, engine);
        else if (action == NativeCommand::health) dispatch_native_health(ticket, fields, *snapshot, native_owner == ResidentOwner::guest);
        else if (action == NativeCommand::reload_fixture) dispatch_reload_fixture(ticket, fields, *snapshot, engine);
        else if (action == NativeCommand::reload_project) dispatch_reload_projection(ticket, fields, *snapshot, engine);
        else if (action == NativeCommand::inventory_capture || action == NativeCommand::inventory_apply)
            dispatch_guest_inventory(ticket, action, fields, *snapshot, engine, typed_body);
        else if (action == NativeCommand::resident_door_dispatch || action == NativeCommand::resident_door_project ||
                 action == NativeCommand::resident_door_preview_cancel)
            dispatch_resident_door(ticket, action, fields, *snapshot, engine);
        else if (action == NativeCommand::resident_lockpick_project)
            dispatch_resident_lockpick_project(ticket, fields, *snapshot, engine);
        else if (action == NativeCommand::resident_lockpick)
            dispatch_resident_lockpick(ticket, fields, *snapshot, engine);
        else if (action == NativeCommand::resident_inventory_layout)
            dispatch_resident_inventory_layout(ticket, fields, *snapshot, engine);
        else if (action == NativeCommand::resident_personal_consumable || action == NativeCommand::resident_cooked_meal ||
                 action == NativeCommand::resident_passive_tick)
            dispatch_resident_personal_consumable(ticket, action, fields, *snapshot, engine);
        else if (action == NativeCommand::resident_weapon_shot || action == NativeCommand::resident_weapon_contact ||
                 action == NativeCommand::resident_weapon_reload_result)
            dispatch_resident_weapon_shot(ticket, action, fields, *snapshot, engine);
        else if (action == NativeCommand::resident_melee_contact)
            dispatch_resident_melee(ticket, fields, *snapshot, engine);
        else if (action == NativeCommand::resident_dig_contact)
            dispatch_resident_dig(ticket, fields, *snapshot, engine);
        else if (action == NativeCommand::resident_prop_host)
            dispatch_resident_prop_host(ticket, fields, *snapshot, engine);
        else if (action == NativeCommand::resident_mindcore_carry)
            dispatch_resident_mindcore_carry(ticket, fields, *snapshot, engine);
        else if (action == NativeCommand::resident_scientist_progress)
            dispatch_resident_scientist_progress(ticket, fields, *snapshot, engine, native_owner);
        else if (action == NativeCommand::resident_mindcore_guest_lease)
            dispatch_resident_mindcore_guest_lease(ticket, fields, *snapshot, engine);
        else if (action == NativeCommand::resident_tape_authority)
            dispatch_resident_tape_authority(ticket, fields, *snapshot, engine);
        else if (action == NativeCommand::resident_package_handoff)
            dispatch_resident_package_handoff(ticket, fields, *snapshot, engine);
        else if (action == NativeCommand::resident_sealed_package)
            dispatch_resident_sealed_package(ticket, fields, *snapshot, engine);
        else if (action == NativeCommand::resident_tape_project)
            dispatch_resident_tape_project(ticket, fields, *snapshot, engine);
        else if (action == NativeCommand::resident_weapon_prop_ack)
            dispatch_projectile_prop_ack(ticket, fields, engine);
        else if (action == NativeCommand::resident_tape_notice)
            dispatch_resident_tape_notice(ticket, fields, *snapshot, engine);
        else if (action == NativeCommand::resident_cash_popup)
            dispatch_resident_cash_popup(ticket, fields, *snapshot, engine);
        else if (action == NativeCommand::resident_ladder_apply)
            dispatch_resident_ladder(ticket, action, fields, engine);
        else if (action == NativeCommand::resident_prop_arm || action == NativeCommand::resident_prop_refuse)
            dispatch_resident_prop_guest(ticket, action, fields, *snapshot, engine);
        else if (action == NativeCommand::resident_power_report)
            dispatch_resident_power_report(ticket, fields, *snapshot, engine);
        else if (action == NativeCommand::resident_power_project || action == NativeCommand::resident_power_release)
            dispatch_resident_power_project(ticket, action, fields, *snapshot, engine);
        else if (action == NativeCommand::resident_breakables_project || action == NativeCommand::resident_acid_project ||
                 action == NativeCommand::resident_fixed_project || action == NativeCommand::resident_drum_fire_project ||
                 action == NativeCommand::resident_mobile_canisters_project || action == NativeCommand::resident_stock_explosion_play ||
                 action == NativeCommand::resident_electrodes_project || action == NativeCommand::resident_angler_project ||
                 action == NativeCommand::resident_jammer_project || action == NativeCommand::resident_runtime_walls_project)
            dispatch_resident_world_roster(ticket, action, fields, *snapshot, engine, typed_body);
        else if (resident_weather_command(action))
            dispatch_resident_weather(ticket, action, fields, *snapshot, engine);
        else if (action == NativeCommand::resident_weapon_cues)
            dispatch_resident_weapon_cues(ticket, fields, *snapshot, engine, native_owner);
        else if (action == NativeCommand::resident_voice)
            dispatch_resident_voice(ticket, fields, *snapshot, engine, native_owner);
        else if (action == NativeCommand::resident_avatar)
            dispatch_resident_avatar(ticket, fields, *snapshot, engine, native_owner, typed_body);
        else if (resident_quest_command(action))
            dispatch_resident_quest(ticket, action, fields, engine, typed_body);
        else if (action == NativeCommand::resident_rest_inspect || action == NativeCommand::resident_rest_apply)
            dispatch_resident_rest(ticket, action, fields, engine);
        else if (action == NativeCommand::resident_take_ammo_guest || action == NativeCommand::resident_take_ammo_host)
            dispatch_resident_take_ammo(ticket, action, fields, *snapshot, engine);
        else if (action == NativeCommand::resident_party_host || action == NativeCommand::resident_party_guest ||
                 action == NativeCommand::resident_party_markers)
            dispatch_resident_party(ticket, action, fields, engine);
        else if (action == NativeCommand::resident_hurt)
            dispatch_resident_hurt(ticket, action, fields, engine);
        else if (action == NativeCommand::resident_wipe_host || action == NativeCommand::resident_wipe_guest)
            dispatch_resident_wipe(ticket, action, fields, engine);
        else if (action == NativeCommand::resident_escape)
            dispatch_resident_escape(ticket, action, fields, engine);
        else if (action == NativeCommand::resident_wallet_sync || action == NativeCommand::resident_wallet_report)
            dispatch_resident_wallet(ticket, action, fields, engine);
        else if (action == NativeCommand::resident_reputation_project)
            dispatch_resident_reputation(ticket, fields, engine, typed_body);
        else if (action == NativeCommand::resident_sewer_guest || action == NativeCommand::resident_sewer_host)
        {
            const bool host = action == NativeCommand::resident_sewer_host;
            const auto size = host ? 9 : fields[1] == silverfish::native_resident_sewer::view_action ? 8 : 7;
            if (!claim_native_command(ticket, action, fields.size() == size)) return;
            auto reply = silverfish::native_resident_sewer::dispatch(silverfish::native_title_startup::command_world(engine),
                fields, typed_body ? std::string_view{*typed_body} : std::string_view{}, host);
            publish_reply_frame(ticket, std::make_shared<const std::string>(std::move(reply)));
        }
        else if (action == NativeCommand::resident_barter_view)
        {
            if (!claim_native_command(ticket, action, barter_view_field_count(fields[1], fields.size()))) return;
            auto body = silverfish::native_resident_barter::dispatch_guest(
                silverfish::native_title_startup::command_world(engine), fields,
                typed_body ? std::string_view{*typed_body} : std::string_view{});
            publish_reply_frame(ticket, std::make_shared<const std::string>(std::move(body)));
        }
        else if (action == NativeCommand::resident_barter_catalog || action == NativeCommand::resident_barter_exchange)
        {
            const bool catalog = action == NativeCommand::resident_barter_catalog;
            const std::size_t required = catalog ? 6 : 11;
            if (!claim_native_command(ticket, action, fields.size() == required || fields.size() == required + 1)) return;
            auto body = silverfish::native_resident_barter::dispatch(
                silverfish::native_title_startup::command_world(engine), catalog, fields);
            publish_reply_frame(ticket, std::make_shared<const std::string>(std::move(body)));
        }
        else if (action == NativeCommand::resident_shop_item)
            dispatch_resident_shop_item(ticket, action, fields, engine);
        else if (action == NativeCommand::resident_shop_view || action == NativeCommand::resident_merchant)
            dispatch_resident_shop(ticket, action, fields, engine, typed_body);
        else if (action == NativeCommand::resident_throwable)
            dispatch_resident_throwable(ticket, fields, engine);
        else if (action == NativeCommand::resident_weapon_reload)
            dispatch_resident_weapon_reload(ticket, fields, *snapshot, engine);
        else if (action == NativeCommand::resident_equipment_select)
            dispatch_resident_equipment(ticket, fields, *snapshot, engine);
        else if (resident_loot_command(action))
        {
            if (action == NativeCommand::resident_bag_frame || action == NativeCommand::resident_bag_claim ||
                action == NativeCommand::resident_bag_read || action == NativeCommand::resident_bag_apply ||
                action == NativeCommand::resident_bag_receipt)
                dispatch_resident_bag(ticket, action, fields, engine, native_owner == ResidentOwner::host, typed_body);
            else if (action == NativeCommand::resident_placed_claim || action == NativeCommand::resident_placed_view)
            dispatch_placed_pickup(ticket, action, fields, *snapshot, engine);
            else if (action == NativeCommand::resident_placed_respawns)
                dispatch_placed_respawns(ticket, action, fields, engine);
            else if (action == NativeCommand::resident_world_loot_frame || action == NativeCommand::resident_world_loot_claim ||
                action == NativeCommand::resident_world_loot_retire || action == NativeCommand::resident_world_loot_cancel_preview ||
                action == NativeCommand::resident_world_drop_release)
                dispatch_resident_world_loot(ticket, action, fields, *snapshot, engine, native_owner == ResidentOwner::host);
            else if (action == NativeCommand::resident_transport_stock)
                dispatch_resident_transport_stock(ticket, fields, *snapshot, engine);
            else if (action == NativeCommand::resident_matrix_stock)
                dispatch_resident_matrix_stock(ticket, fields, *snapshot, engine, typed_body);
            else if (action == NativeCommand::resident_rest_travel)
                dispatch_resident_rest_travel(ticket, fields, *snapshot, engine);
            else if (action == NativeCommand::resident_cube_options)
                dispatch_resident_cube_options(ticket, fields, *snapshot, engine);
            else if (action == NativeCommand::resident_dream_stock)
                dispatch_resident_dream_stock(ticket, fields, *snapshot, engine);
            else if (action == NativeCommand::resident_drop_escrow)
                dispatch_resident_drop_escrow(ticket, fields, *snapshot, engine);
            else dispatch_resident_crate(ticket, action, fields, *snapshot, engine);
        }
        else if (resident_guest_command(action))
            dispatch_resident_guest(ticket, action, *command_fields, *snapshot, engine, native_owner == ResidentOwner::guest);
        else dispatch_resident_host(ticket, action, *command_fields, *snapshot, engine);
    }

    int read_health_dispatch_profile(const Lua& lua)
    {
        if (lua.get_stack_size() != 0 || !RC::Unreal::IsInGameThreadRaw()) return 0;
        std::string lines;
        for (const auto& receipt : health_profile) lines.append(*receipt);
        lua.set_string(lines);
        return 1;
    }

    int probe_native_health_dispatch(const Lua& lua)
    {
        if (lua.get_stack_size() != 1 || !lua.is_string() || !RC::Unreal::IsInGameThreadRaw()) return 0;
        const auto line = lua.get_string();
        const auto command_fields = line.size() <= native_command_limit ? parse_native_command(line) : std::nullopt;
        std::shared_ptr<const std::string> snapshot;
        {
            std::lock_guard lock(status_mutex);
            snapshot = status_frame;
        }
        bool qualified = false;
        if (command_fields && snapshot)
        {
            const std::span<const std::string_view> fields{command_fields->values.data(), command_fields->count};
            qualified = health_status_sequence(fields, *snapshot) && silverfish::native_guest_health::prepare(fields);
        }
        lua.set_bool(qualified);
        return 1;
    }

    int read_clock_dispatch_profile(const Lua& lua)
    {
        if (lua.get_stack_size() != 0 || !RC::Unreal::IsInGameThreadRaw()) return 0;
        lua.set_integer(clock_profile.accepted);
        lua.set_integer(clock_profile.refused);
        lua.set_string(clock_profile.id);
        lua.set_string(clock_profile.map);
        lua.set_string(clock_profile.pawn);
        lua.set_string(clock_profile.epoch);
        lua.set_integer(clock_profile.clock_sequence);
        lua.set_integer(clock_profile.status_sequence);
        return 8;
    }

    int publish(const Lua& lua)
    {
        if (lua.get_stack_size() != 2 || !lua.is_integer(1) || !lua.is_string(2)) return 0;
        // UE4SS removes each argument as it is read.
        const auto ticket = lua.get_integer();
        const auto frame = lua.get_string();
        publish_reply_frame(ticket, !frame.empty() && frame.size() <= reply_limit
            ? std::make_shared<const std::string>(frame) : nullptr);
        return 0;
    }

    bool publish_status_snapshot(std::shared_ptr<const std::string> snapshot)
    {
        bool published{};
        {
            // Snapshot publication should not wait for gameplay ticket or input queue work.
            std::lock_guard lock(status_mutex);
            if (worker_status_enabled || resident_status_enabled)
            {
                published = snapshot != nullptr;
                // Retire the previous buffer after releasing the bridge lock.
                status_frame.swap(snapshot);
                if (published) ++status_revision;
            }
        }
        return published;
    }

    int publish_status_frame(const Lua& lua, std::shared_ptr<const std::string> snapshot)
    {
        lua.set_bool(publish_status_snapshot(std::move(snapshot)));
        return 1;
    }

    int publish_status(const Lua& lua)
    {
        if (lua.get_stack_size() != 1 || !lua.is_string()) return 0;
        const auto text = lua.get_string();
        if (text.empty() || text.size() > reply_limit) return publish_status_frame(lua, nullptr);
        return publish_status_frame(lua, std::make_shared<const std::string>(text));
    }

    bool append_session_row(std::string& frame, const SessionRows& rows, lua_Integer marker,
        lua_State* stack, int local_health_index)
    {
        if (marker == -1)
        {
            frame.append(rows.hosting ? "session\thost\thosting\t" : "session\tclient\tconnected\t");
            append_status_field(frame, rows.map);
            frame.push_back('\t');
            frame.append(std::to_string(rows.clients));
            frame.append(rows.hosting ? "\t0" : "\t1");
            return true;
        }
        if (marker < 1 || static_cast<std::uint64_t>(marker) > rows.pawns.size()) return false;
        const auto& pawn = rows.pawns[static_cast<std::size_t>(marker - 1)];
        frame.append("pawn\t");
        frame.append(pawn_slot(pawn.guest_slot));
        frame.push_back('\t');
        append_status_field(frame, pawn.name);
        frame.push_back('\t');
        std::array<char, 64> buffer;
        if (!pawn.guest_slot)
        {
            frame.append(lua_isnil(stack, local_health_index) ? "-" : number_field(stack, local_health_index, buffer));
        }
        else frame.append(pawn.health ? number_field(*pawn.health, buffer) : "-");
        for (const double value : {pawn.x, pawn.y, pawn.z})
        {
            frame.push_back('\t');
            frame.append(number_field(value, buffer));
        }
        frame.push_back('\t');
        append_status_field(frame, pawn.controller);
        frame.push_back('\t');
        frame.append(number_field(pawn.maximum, buffer));
        return true;
    }

    const SessionRows* scoped_session_rows(lua_State* stack)
    {
        if (!RC::Unreal::IsInGameThreadRaw() || !session_rows || !lua_isinteger(stack, 2) ||
            lua_tointeger(stack, 2) != session_token ||
            (!lua_isnil(stack, 3) && lua_type(stack, 3) != LUA_TNUMBER)) return nullptr;
        return &*session_rows;
    }

    std::shared_ptr<const std::string> join_status_rows(lua_State* stack, int index, const SessionRows* native_rows = nullptr)
    {
        const auto count = lua_rawlen(stack, index);
        if (count > reply_limit + 1) return {};
        std::string frame;
        frame.reserve((std::min)(count * 160, std::size_t{65536}));
        for (std::size_t row_index = 1; row_index <= count; ++row_index)
        {
            lua_rawgeti(stack, index, static_cast<lua_Integer>(row_index));
            if (native_rows && lua_isinteger(stack, -1))
            {
                const auto marker = lua_tointeger(stack, -1);
                lua_pop(stack, 1);
                if (row_index != 1) frame.push_back('\n');
                if (!append_session_row(frame, *native_rows, marker, stack, 3) || frame.size() > reply_limit) return {};
                continue;
            }
            std::size_t size{};
            const auto* row = lua_type(stack, -1) == LUA_TSTRING ? lua_tolstring(stack, -1, &size) : nullptr;
            const std::size_t separator = row_index != 1;
            if (!row || size + separator > reply_limit - frame.size())
            {
                lua_pop(stack, 1);
                return {};
            }
            if (separator) frame.push_back('\n');
            frame.append(row, size);
            lua_pop(stack, 1);
        }
        if (frame.empty()) return nullptr;
        return std::make_shared<const std::string>(std::move(frame));
    }

    int publish_status_rows(const Lua& lua)
    {
        auto* stack = lua.get_lua_state();
        if (lua_type(stack, 1) != LUA_TTABLE) return 0;
        const auto count = lua_gettop(stack);
        if (count == 1) return publish_status_frame(lua, join_status_rows(stack, 1));
        if (count != 4 || !lua_isboolean(stack, 4)) return 0;
        const auto* native_rows = scoped_session_rows(stack);
        auto frame = native_rows ? join_status_rows(stack, 1, native_rows) : nullptr;
        if (!frame) return 0;
        const bool published = publish_status_snapshot(frame);
        lua.set_bool(published);
        if (published && !lua_toboolean(stack, 4)) return 1;
        // The diagnostic mirror and a detached worker use the same bytes.
        lua.set_string(*frame);
        return 2;
    }

    int format_native_session_status_rows(const Lua& lua)
    {
        auto* stack = lua.get_lua_state();
        if (lua_gettop(stack) != 3 || lua_type(stack, 1) != LUA_TTABLE) return 0;
        const auto* native_rows = scoped_session_rows(stack);
        const auto frame = native_rows ? join_status_rows(stack, 1, native_rows) : nullptr;
        if (!frame) return 0;
        lua.set_string(*frame);
        return 1;
    }

    int publish_reply_rows(const Lua& lua)
    {
        auto* stack = lua.get_lua_state();
        if (lua_gettop(stack) != 3 || !lua_isinteger(stack, 1) ||
            lua_type(stack, 2) != LUA_TTABLE || lua_type(stack, 3) != LUA_TBOOLEAN) return 0;
        const auto ticket = lua_tointeger(stack, 1);
        const auto periodic = lua_toboolean(stack, 3);
        auto frame = join_status_rows(stack, 2);
        publish_reply_frame(ticket, frame);
        if (periodic) return publish_status_frame(lua, std::move(frame));
        return 0;
    }

    int read_heartbeat(const Lua& lua, const std::int64_t& mailbox)
    {
        bool active{};
        std::int64_t stamp{};
        {
            std::lock_guard lock(mutex);
            active = attached;
            stamp = mailbox;
        }
        lua.set_bool(active);
        if (!active || !stamp) return 1;
        lua.set_integer(stamp);
        return 2;
    }

    int read_native_events_heartbeat(const Lua& lua)
    {
        return read_heartbeat(lua, native_events_heartbeat);
    }

    int read_stock_board_heartbeat(const Lua& lua)
    {
        return read_heartbeat(lua, stock_board_heartbeat);
    }

    int read_host_dig_heartbeat(const Lua& lua)
    {
        return read_heartbeat(lua, host_dig_heartbeat);
    }

    int read_zone_heartbeat(const Lua& lua)
    {
        return read_heartbeat(lua, zone_heartbeat);
    }

    int read_zone_roster(const Lua& lua)
    {
        bool active{};
        std::string roster;
        {
            std::lock_guard lock(mutex);
            active = attached;
            if (active) roster = zone_roster;
        }
        lua.set_bool(active);
        if (roster.empty()) return 1;
        lua.set_string(roster);
        return 2;
    }

    int read_guest_interaction_lease(const Lua& lua)
    {
        if (lua.get_stack_size() != 2 || !lua.is_string(1) || !lua.is_string(2)) return 0;
        const auto area = lua.get_string();
        const auto pawn = lua.get_string();
        bool active{};
        std::int64_t stamp{};
        std::uint32_t features{};
        {
            std::lock_guard lock(mutex);
            active = attached;
            if (active && guest_interaction_lease.area == area && guest_interaction_lease.pawn == pawn)
            {
                stamp = guest_interaction_lease.stamp;
                features = guest_interaction_lease.features;
            }
        }
        lua.set_bool(active);
        if (!stamp) return 1;
        lua.set_integer(stamp);
        lua.set_integer(features);
        return 3;
    }

    int publish_heartbeat(std::int64_t stamp, std::int64_t& mailbox, bool accept_clear = false)
    {
        if (stamp < 0 || (!stamp && !accept_clear)) return 0;
        std::lock_guard lock(mutex);
        if (!attached) return 0;
        mailbox = stamp;
        return 1;
    }

    int take_presentation(const Lua& lua, std::string& mailbox)
    {
        bool active{};
        std::string frame;
        {
            // A missed sample stays queued until the next update or until replaced.
            std::unique_lock lock(mutex, std::try_to_lock);
            if (!lock) return 0;
            active = attached;
            frame.swap(mailbox);
        }
        lua.set_bool(active);
        if (frame.empty()) return 1;
        lua.set_string(frame);
        return 2;
    }

    int take_prop_poses(const Lua& lua)
    {
        return take_presentation(lua, prop_poses);
    }

    int take_avatar_poses(const Lua& lua)
    {
        return take_presentation(lua, remote_avatar_poses);
    }

    int take_remote_footsteps(const Lua& lua)
    {
        std::string frame;
        {
            std::unique_lock lock(mutex, std::try_to_lock);
            if (!lock) return 0;
            if (attached && std::chrono::steady_clock::now() < remote_footsteps_expires)
                frame.swap(remote_footsteps);
            else
                remote_footsteps.clear();
        }
        if (frame.empty()) return 0;
        lua.set_string(frame);
        return 1;
    }

    int publish_presentation(const Lua& lua, std::string& mailbox, std::uint32_t limit)
    {
        if (lua.get_stack_size() != 1 || !lua.is_string()) return 0;
        const auto frame = lua.get_string();
        bool published = false;
        {
            std::unique_lock lock(mutex, std::try_to_lock);
            if (lock && attached && !frame.empty() && frame.size() <= limit)
            {
                mailbox.assign(frame);
                published = true;
            }
        }
        lua.set_bool(published);
        return 1;
    }

    int publish_avatar_pose(const Lua& lua)
    {
        return publish_presentation(lua, local_avatar_pose, avatar_poses_limit);
    }

    int publish_local_prop_pose(const Lua& lua)
    {
        return publish_presentation(lua, local_prop_pose, local_prop_pose_limit);
    }

    int publish_stock_loot_motion(const Lua& lua)
    {
        return publish_presentation(lua, stock_loot_motion, stock_loot_motion_limit);
    }

    void clear_weapon_cues()
    {
        weapon_cues.clear();
        weapon_cue_area.clear();
        weapon_cue_bytes = 0;
    }

    bool enqueue_weapon_cue(std::string_view area, std::string_view record, std::int64_t remaining)
    {
        if (area.empty() || area.size() > weapon_cue_area_limit || area.find_first_of("\r\n") != area.npos ||
            record.empty() || record.size() > weapon_cue_limit || record.find_first_of("\r\n") != record.npos ||
            area.size() + record.size() + 2 > weapon_cues_limit || remaining <= 0 || remaining > weapon_cue_ttl_ms)
            return false;
        const auto expires = std::chrono::steady_clock::now() + std::chrono::milliseconds(remaining);
        bool active{};
        {
            std::lock_guard lock(mutex);
            active = attached && weapon_cues_enabled;
            if (active)
            {
                if (weapon_cue_area != area)
                {
                    clear_weapon_cues();
                    weapon_cue_area.assign(area);
                }
                const auto cost = record.size() + 1;
                while (weapon_cues.size() >= weapon_cue_capacity ||
                       area.size() + 1 + weapon_cue_bytes + cost > weapon_cues_limit)
                {
                    weapon_cue_bytes -= weapon_cues.front().record.size() + 1;
                    weapon_cues.pop_front();
                }
                weapon_cues.push_back({std::string(record), expires});
                weapon_cue_bytes += cost;
                // Keep footsteps on their periodic pass. A local shot or impact can leave immediately.
                if (!record.starts_with("step|")) resident_crate_input_wake.published_weapon_cue();
            }
        }
        return active;
    }

    int publish_script_weapon_cue(const Lua& lua)
    {
        if (lua.get_stack_size() != 3 || !lua.is_string(1) || !lua.is_string(2) || !lua.is_integer(3)) return 0;
        const auto area = lua.get_string();
        const auto record = lua.get_string();
        lua.set_bool(enqueue_weapon_cue(area, record, lua.get_integer()));
        return 1;
    }

    int clear_local_weapon_cues(const Lua&)
    {
        std::lock_guard lock(mutex);
        clear_weapon_cues();
        return 0;
    }

    std::uint32_t take_local_pose(std::string& mailbox, char* buffer, std::uint32_t capacity)
    {
        std::lock_guard lock(mutex);
        if (!attached || !buffer || mailbox.empty() || capacity < mailbox.size()) return 0;
        const auto size = static_cast<std::uint32_t>(mailbox.size());
        std::memcpy(buffer, mailbox.data(), size);
        mailbox.clear();
        return size;
    }
}

extern "C" __declspec(dllexport) int SilverfishBridgeOpenV1()
{
    std::lock_guard lock(mutex);
    if (!runtime_initialized || attached || native_title_retiring.load(std::memory_order_relaxed) ||
        native_resident_retiring) return 0;
    if (!script_driver_ready)
    {
        const auto requested = native_resident_requested();
        if (requested == ResidentOwner::none || coop_lua_registered ||
            !native_dispatch_installed.load(std::memory_order_acquire) ||
            BridgeClock::now() >= native_resident_title_expiry) return 0;
        native_resident_owner = requested;
    }
    attached = true;
    return 1;
}

extern "C" __declspec(dllexport) int SilverfishBridgeOpenResidentV2(std::uint32_t role, std::uint64_t title_sequence)
{
    const auto requested = role == 1 ? ResidentOwner::host : role == 2 ? ResidentOwner::guest : ResidentOwner::none;
    if (!native_selectable_requested() || requested == ResidentOwner::none || !title_sequence) return 0;
    std::scoped_lock lock(mutex, status_mutex);
    if (!runtime_initialized || !resident_status_enabled || coop_lua_registered || script_driver_ready ||
        attached || native_title_attached || native_title_retiring.load(std::memory_order_relaxed) ||
        native_resident_owner != ResidentOwner::none || native_resident_retiring ||
        !native_dispatch_installed.load(std::memory_order_acquire) || !status_frame ||
        title_sequence < native_resident_title.first || title_sequence > native_resident_title.last ||
        BridgeClock::now() >= native_resident_title.expiry) return 0;
    native_resident_pending = requested;
    status_frame.reset();
    attached = true;
    return 1;
}

extern "C" __declspec(dllexport) int SilverfishBridgeOpenNativeTitleV1()
{
    std::lock_guard lock(mutex);
    if (native_selectable_requested() || native_resident_requested() != ResidentOwner::none ||
        !runtime_initialized || script_driver_ready || attached ||
        native_title_retiring.load(std::memory_order_relaxed) ||
        silverfish::native_save_scope::active() || !silverfish::native_title_startup::command_attachment_ready()) return 0;
    native_title_attached = attached = true;
    native_title_needs_status.store(true, std::memory_order_release);
    return 1;
}

extern "C" __declspec(dllexport) void SilverfishBridgeCloseV1()
{
    std::scoped_lock lock(mutex, status_mutex);
    detach_worker();
}

extern "C" __declspec(dllexport) int SilverfishBridgeEnableStatusV1()
{
    std::scoped_lock lock(mutex, status_mutex);
    worker_status_enabled = attached;
    return worker_status_enabled;
}

extern "C" __declspec(dllexport) int SilverfishBridgeEnableResidentStatusV1()
{
    if (!environment_enabled(L"SILVERFISH_COOP_RESIDENT_TITLE") ||
        !environment_enabled(L"SILVERFISH_COOP_INSTALLED_TITLE")) return 0;
    std::scoped_lock lock(mutex, status_mutex);
    if (!runtime_initialized) return 0;
    resident_status_enabled = true;
    return 1;
}

extern "C" __declspec(dllexport) int SilverfishSteamFrameCaptureV1(std::uint32_t enabled)
{
    if (enabled > 1 || (enabled && !native_dispatch_installed.load(std::memory_order_acquire))) return 0;
    silverfish::steam_frame_timing::collector.enable(enabled != 0);
    return 1;
}

extern "C" __declspec(dllexport) int SilverfishSteamFrameSampleV1(
    silverfish::steam_frame_timing::Sample* output, std::uint32_t size)
{
    if (!output || size != sizeof(*output)) return 0;
    *output = silverfish::steam_frame_timing::collector.take().timing;
    return 1;
}

extern "C" __declspec(dllexport) int SilverfishSteamFrameSampleV2(
    silverfish::steam_frame_timing::SampleWithHistogram* output, std::uint32_t size)
{
    if (!output || size != sizeof(*output)) return 0;
    *output = silverfish::steam_frame_timing::collector.take();
    return 1;
}

extern "C" __declspec(dllexport) int SilverfishSteamFrameSampleV3(
    silverfish::steam_frame_timing::SampleWithWorkV3* output, std::uint32_t size)
{
    if (!output || size != sizeof(*output)) return 0;
    const auto sample = silverfish::steam_frame_timing::collector.take_with_work();
    output->histogram = sample.histogram;
    std::copy_n(sample.total_work.begin(), output->total_work.size(), output->total_work.begin());
    std::copy_n(sample.longest_frame_work.begin(), output->longest_frame_work.size(), output->longest_frame_work.begin());
    return 1;
}

extern "C" __declspec(dllexport) int SilverfishSteamFrameSampleV4(
    silverfish::steam_frame_timing::SampleWithWork* output, std::uint32_t size)
{
    if (!output || size != sizeof(*output)) return 0;
    *output = silverfish::steam_frame_timing::collector.take_with_work();
    return 1;
}

extern "C" __declspec(dllexport) std::uint64_t SilverfishBridgeStatusRevisionV1()
{
    std::lock_guard lock(status_mutex);
    return status_frame ? status_revision : 0;
}

extern "C" __declspec(dllexport) std::uint32_t SilverfishBridgeCopyStatusV1(
    std::uint64_t previous, char* buffer, std::uint32_t capacity, std::uint64_t* revision)
{
    if (!buffer || !revision) return 0;
    std::shared_ptr<const std::string> snapshot;
    std::uint64_t version{};
    {
        std::lock_guard lock(status_mutex);
        if (!status_frame || status_revision == previous) return 0;
        snapshot = status_frame;
        version = status_revision;
    }
    const auto size = static_cast<std::uint32_t>(snapshot->size());
    if (capacity >= size)
    {
        std::memcpy(buffer, snapshot->data(), size);
        *revision = version;
    }
    return size;
}

extern "C" __declspec(dllexport) int SilverfishBridgeInputReadyV1()
{
    std::lock_guard lock(mutex);
    return !input.empty();
}

extern "C" __declspec(dllexport) std::uint64_t SilverfishBridgeStartResidentCrateInputWakeV1()
{
    std::lock_guard lock(mutex);
    const auto role = native_resident_owner != ResidentOwner::none ? native_resident_owner : native_resident_pending;
    if (!attached || coop_lua_registered || native_resident_retiring || role == ResidentOwner::none) return 0;
    using Seat = silverfish::local_bridge::ResidentCrateInputWake::Seat;
    return resident_crate_input_wake.start(role == ResidentOwner::host ? Seat::host : Seat::guest);
}

extern "C" __declspec(dllexport) int SilverfishBridgeWaitResidentCrateInputWakeV1(
    std::uint64_t token, std::uint64_t* cursor, std::uint32_t timeout_ms)
{
    if (!cursor) return -1;
    std::unique_lock lock(mutex);
    return resident_crate_input_wake.wait(lock, token, *cursor, std::chrono::milliseconds{std::min(timeout_ms, 1000u)});
}

extern "C" __declspec(dllexport) void SilverfishBridgeStopResidentCrateInputWakeV1(std::uint64_t token)
{
    std::lock_guard lock(mutex);
    resident_crate_input_wake.retire(token);
}

extern "C" __declspec(dllexport) std::uint32_t SilverfishBridgeMaxInputRecordV1()
{
    return std::max(resident_item_use_limit, resident_drop_input_limit);
}

extern "C" __declspec(dllexport) int SilverfishBridgeEnableCrateOutcomeInputV1(std::uint32_t record_capacity)
{
    std::lock_guard lock(mutex);
    if (!attached || record_capacity < crate_outcome_input_limit) return 0;
    crate_outcome_input_enabled = true;
    return 1;
}

extern "C" __declspec(dllexport) std::uint32_t SilverfishBridgeReadInputV1(char* buffer, std::uint32_t capacity)
{
    std::lock_guard lock(mutex);
    if (!buffer || input.empty() || capacity < input.front().size()) return 0;
    const auto& record = input.front();
    const auto size = static_cast<std::uint32_t>(record.size());
    std::memcpy(buffer, record.data(), size);
    input.pop_front();
    return size;
}

extern "C" __declspec(dllexport) std::uint32_t SilverfishBridgeReadInputBatchV1(
    char* buffer, std::uint32_t capacity, std::uint16_t* lengths, std::uint32_t limit)
{
    if (!buffer || !lengths || !limit || limit > input_capacity || capacity < limit * input_limit) return 0;
    std::array<std::string, input_capacity> pending;
    std::uint32_t count{};
    {
        std::lock_guard lock(mutex);
        std::size_t remaining = capacity;
        while (count < limit && !input.empty() && input.front().size() <= remaining)
        {
            remaining -= input.front().size();
            pending[count++] = std::move(input.front());
            input.pop_front();
        }
    }
    for (std::uint32_t index = 0; index < count; ++index)
    {
        const auto& record = pending[index];
        lengths[index] = static_cast<std::uint16_t>(record.size());
        std::memcpy(buffer, record.data(), record.size());
        buffer += record.size();
    }
    return count;
}

extern "C" __declspec(dllexport) int SilverfishBridgePublishNativeEventsHeartbeatV1(std::int64_t stamp)
{
    return publish_heartbeat(stamp, native_events_heartbeat);
}

extern "C" __declspec(dllexport) int SilverfishBridgePublishStockBoardHeartbeatV1(std::int64_t stamp)
{
    return publish_heartbeat(stamp, stock_board_heartbeat);
}

extern "C" __declspec(dllexport) int SilverfishBridgePublishHostDigHeartbeatV1(std::int64_t stamp)
{
    return publish_heartbeat(stamp, host_dig_heartbeat, true);
}

extern "C" __declspec(dllexport) int SilverfishBridgePublishNativeZoneLeaseV1(
    std::int64_t stamp, const char* roster, std::uint32_t size)
{
    if (stamp <= 0 || size >= zone_roster_limit || (size && !roster)) return 0;
    std::lock_guard lock(mutex);
    if (!attached) return 0;
    // A one-off rest or transport command only renews the stamp.
    if (roster) zone_roster.assign(roster, size);
    zone_heartbeat = stamp;
    return 1;
}

extern "C" __declspec(dllexport) int SilverfishBridgePublishGuestInteractionLeaseV1(
    std::int64_t stamp, std::uint32_t features, const char* area, std::uint32_t area_size,
    const char* pawn, std::uint32_t pawn_size)
{
    if (features & ~guest_interaction_features) return 0;
    std::lock_guard lock(mutex);
    if (!attached) return 0;
    if (!features)
    {
        if (stamp || area_size || pawn_size) return 0;
        guest_interaction_lease = {};
        return 1;
    }
    if (stamp <= 0 || !area || !area_size || area_size > guest_interaction_area_limit ||
        !pawn || !pawn_size || pawn_size > guest_interaction_pawn_limit) return 0;
    guest_interaction_lease.stamp = stamp;
    guest_interaction_lease.features = features;
    guest_interaction_lease.area.assign(area, area_size);
    guest_interaction_lease.pawn.assign(pawn, pawn_size);
    return 1;
}

extern "C" __declspec(dllexport) int SilverfishBridgePublishGuestSprintsV1(const char* data, std::uint32_t size)
{
    if (!data || !size || size > guest_sprint_frame_limit) return 0;
    std::lock_guard lock(mutex);
    if (!attached || native_resident_owner != ResidentOwner::host || native_resident_retiring) return 0;
    guest_sprint_frame.fields.assign(data, size);
    guest_sprint_frame.expires = BridgeClock::now() + std::chrono::milliseconds(1500);
    return 1;
}

extern "C" __declspec(dllexport) int SilverfishBridgePublishPropPosesV1(const char* data, std::uint32_t size)
{
    if (!data || !size || size > prop_poses_limit) return 0;
    std::lock_guard lock(mutex);
    if (!attached) return 0;
    prop_poses.assign(data, size);
    return 1;
}

extern "C" __declspec(dllexport) std::uint32_t SilverfishBridgeTakeAvatarPoseV1(char* buffer, std::uint32_t capacity)
{
    return take_local_pose(local_avatar_pose, buffer, capacity);
}

extern "C" __declspec(dllexport) std::uint32_t SilverfishBridgeTakeLocalPropPoseV1(char* buffer, std::uint32_t capacity)
{
    return take_local_pose(local_prop_pose, buffer, capacity);
}

extern "C" __declspec(dllexport) std::uint32_t SilverfishBridgeTakeStockLootMotionV1(char* buffer, std::uint32_t capacity)
{
    return take_local_pose(stock_loot_motion, buffer, capacity);
}

extern "C" __declspec(dllexport) int SilverfishBridgeEnableLocalWeaponCuesV1()
{
    std::lock_guard lock(mutex);
    weapon_cues_enabled = attached;
    return weapon_cues_enabled;
}

extern "C" __declspec(dllexport) std::uint32_t SilverfishBridgeTakeLocalWeaponCuesV1(char* buffer, std::uint32_t capacity)
{
    if (!buffer || capacity < weapon_cues_limit) return 0;
    std::deque<WeaponCue> pending;
    std::string area;
    {
        std::lock_guard lock(mutex);
        if (!weapon_cues_enabled || weapon_cues.empty()) return 0;
        pending.swap(weapon_cues);
        area.swap(weapon_cue_area);
        weapon_cue_bytes = 0;
    }
    const auto now = std::chrono::steady_clock::now();
    std::size_t size{};
    auto append = [&](const std::string& row) {
        std::memcpy(buffer + size, row.data(), row.size());
        size += row.size();
        buffer[size++] = '\n';
    };
    for (const auto& entry : pending)
    {
        if (entry.expires <= now) continue;
        if (!size) append(area);
        append(entry.record);
    }
    return static_cast<std::uint32_t>(size);
}

extern "C" __declspec(dllexport) int SilverfishBridgePublishAvatarPosesV1(const char* data, std::uint32_t size)
{
    if (!data || !size || size > resident_avatar_poses_limit) return 0;
    const std::string_view frame{data, size};
    const bool motion = frame.starts_with(avatar_motion_tag);
    std::lock_guard lock(mutex);
    if (!attached || (motion ? coop_lua_registered || native_resident_owner == ResidentOwner::none
                             : size > avatar_poses_limit || native_resident_owner != ResidentOwner::none)) return 0;
    remote_avatar_poses.assign(frame);
    remote_avatar_pose_received = BridgeClock::now();
    return 1;
}

extern "C" __declspec(dllexport) int SilverfishBridgePublishFootstepsV1(const char* data, std::uint32_t size)
{
    if (!data || !size || size > remote_footsteps_limit) return 0;
    std::lock_guard lock(mutex);
    if (!attached) return 0;
    const std::string_view frame{data, size};
    const auto now = BridgeClock::now();
    const auto expiry = now + std::chrono::milliseconds(150);
    if (frame.starts_with("native-footsteps-v2\n"))
    {
        while (!resident_footstep_frames.empty() && resident_footstep_frames.front().expires <= now)
            resident_footstep_frames.pop_front();
        if (resident_footstep_frames.size() == resident_footstep_frames_limit)
            resident_footstep_frames.pop_front();
        resident_footstep_frames.push_back({std::string{frame}, expiry});
    }
    else
    {
        remote_footsteps.assign(frame);
        remote_footsteps_expires = expiry;
    }
    return 1;
}

extern "C" __declspec(dllexport) std::uint32_t SilverfishBridgeStashBodyLimitV1()
{
    return silverfish::local_catalog_ticket::stash_body_limit;
}

extern "C" __declspec(dllexport) std::int64_t SilverfishBridgeSubmitV1(const char* data, std::uint32_t size)
{
    if (!data || !size) return 0;
    const std::string_view request{data, size};
    const auto line_end = request.substr(0, native_command_limit).find('\n');
    const auto header = request.substr(0, line_end == request.npos ? size : line_end + 1);
    constexpr std::size_t request_id_size = 32;
    const auto inventory_verb = guest_inventory_apply_action.size();
    const bool inventory_ticket = header.size() > request_id_size + inventory_verb + 2 &&
        header[request_id_size] == '\t' &&
        header.substr(request_id_size + 1, inventory_verb) == guest_inventory_apply_action &&
        header[request_id_size + inventory_verb + 1] == '\t';
    const auto shop_verb = shop_render_action.size();
    const bool shop_ticket = header.size() > request_id_size + shop_verb + 2 &&
        header[request_id_size] == '\t' &&
        header.substr(request_id_size + 1, shop_verb) == shop_render_action &&
        header[request_id_size + shop_verb + 1] == '\t';
    namespace barter = silverfish::native_resident_barter;
    const auto has_verb = [header](std::string_view verb) {
        return header.size() > request_id_size + verb.size() + 2 && header[request_id_size] == '\t' &&
            header.substr(request_id_size + 1, verb.size()) == verb && header[request_id_size + verb.size() + 1] == '\t';
    };
    const bool barter_ticket = has_verb(barter::paint_action) || has_verb(barter::settle_action);
    const bool sewer_ticket = has_verb(silverfish::native_resident_sewer::settlement_action);
    const bool reputation_ticket = has_verb(reputation_project_action);
    const bool avatar_ticket = has_verb("native-resident-avatar-project");
    const bool bag_frame_ticket = has_verb(bag_frame_action);
    const bool bag_apply_ticket = has_verb(bag_apply_action);
    const bool bag_ticket = bag_frame_ticket || bag_apply_ticket;
    const bool matrix_body = has_verb(matrix_stock_action) && request.size() > header.size();
    const bool journal_body = has_verb(quest_project_action) && request.size() > header.size();
    const bool board_body = has_verb(board_open_action) && request.size() > header.size();
    const bool breakables_body = has_verb(breakables_action) && request.size() > header.size();
    const bool quest_body = journal_body || board_body;
    std::shared_ptr<const std::string> typed_body;
    std::string large_catalog;
    if (inventory_ticket || barter_ticket || sewer_ticket || reputation_ticket || avatar_ticket || bag_ticket || matrix_body ||
        quest_body || breakables_body)
    {
        namespace items = silverfish::native_guest_item;
        const auto body = request.substr(header.size());
        const auto limit = board_body ? board_view::catalog_body_limit :
            journal_body ? journal::body_limit : matrix_body ? matrix_body_limit :
            breakables_body ? silverfish::native_anomaly_fields::ordinary_breakable_body_bytes :
            reputation_ticket ? reputation_body_limit :
            avatar_ticket ? avatar_body_limit : sewer_ticket ? silverfish::native_resident_sewer::maximum_body :
            barter_ticket ? 512 * 1024 : bag_frame_ticket ? 20 * 1024 : items::inventory_bootstrap_max_bytes;
        if (line_end == request.npos || body.empty() || body.back() != '\n' || body.size() > limit) return 0;
        try { typed_body = std::make_shared<const std::string>(body); }
        catch (const std::exception&) { return 0; }
    }
    else if ((shop_ticket && size > header.size()) || size > command_limit)
    {
        if (!silverfish::local_catalog_ticket::accepts(request)) return 0;
        large_catalog.assign(request);
    }
    std::lock_guard lock(mutex);
    if (!attached || native_resident_pending != ResidentOwner::none || state != State::idle ||
        last_ticket == std::numeric_limits<std::int64_t>::max()) return 0;
    const auto native_title_action = native_title_attached ? classify_title_command(request) : NativeCommand::none;
    if (native_title_attached && !title_command(native_title_action)) return 0;
    const bool resident_guest = native_resident_owner == ResidentOwner::guest;
    const auto native_action = native_title_attached ? native_title_action :
        classify_native_command(inventory_ticket || barter_ticket || sewer_ticket || reputation_ticket || avatar_ticket ||
            bag_ticket || matrix_body || quest_body || breakables_body ||
            (resident_guest && shop_ticket) ? header : request,
            native_resident_owner);
    const bool clock_fixture = native_action == NativeCommand::clock_fixture;
    if (clock_fixture && !silverfish::native_guest_clock::ordinary_fixture_enabled()) return 0;
    const bool reload_fixture = native_action == NativeCommand::reload_fixture;
    if (reload_fixture && (!environment_enabled(L"SILVERFISH_COOP_HEADLESS") ||
                           !environment_enabled(L"SILVERFISH_COOP_NATIVE_GUEST_RELOAD_FIXTURES"))) return 0;
    const bool resident_clock = resident_guest && (native_action == NativeCommand::clock || clock_fixture);
    const bool resident_health = resident_guest && native_action == NativeCommand::health;
    const bool reload_project = native_action == NativeCommand::reload_project;
    const bool door_project = native_action == NativeCommand::resident_door_project;
    const bool door_preview_cancel = native_action == NativeCommand::resident_door_preview_cancel;
    const bool door_dispatch = native_action == NativeCommand::resident_door_dispatch;
    const bool resident_lockpick = native_action == NativeCommand::resident_lockpick;
    const bool resident_lockpick_project = native_action == NativeCommand::resident_lockpick_project;
    const bool resident_select = native_action == NativeCommand::resident_equipment_select;
    const bool projectile_prop_ack = native_action == NativeCommand::resident_weapon_prop_ack;
    const bool resident_reload = native_action == NativeCommand::resident_weapon_reload;
    const bool resident_layout = native_action == NativeCommand::resident_inventory_layout;
    const bool resident_consumable = native_action == NativeCommand::resident_personal_consumable ||
        native_action == NativeCommand::resident_cooked_meal || native_action == NativeCommand::resident_passive_tick;
    const bool resident_combat = native_action == NativeCommand::resident_weapon_shot ||
        native_action == NativeCommand::resident_weapon_reload_result || native_action == NativeCommand::resident_weapon_contact || native_action == NativeCommand::resident_melee_contact ||
        native_action == NativeCommand::resident_dig_contact || native_action == NativeCommand::resident_throwable;
    const bool power_report = native_action == NativeCommand::resident_power_report;
    const bool power_project = native_action == NativeCommand::resident_power_project;
    const bool power_release = native_action == NativeCommand::resident_power_release;
    const bool world_roster_project = native_action == NativeCommand::resident_breakables_project ||
        native_action == NativeCommand::resident_acid_project || native_action == NativeCommand::resident_fixed_project ||
        native_action == NativeCommand::resident_drum_fire_project || native_action == NativeCommand::resident_mobile_canisters_project ||
        native_action == NativeCommand::resident_stock_explosion_play || native_action == NativeCommand::resident_electrodes_project ||
        native_action == NativeCommand::resident_angler_project || native_action == NativeCommand::resident_jammer_project ||
        native_action == NativeCommand::resident_runtime_walls_project;
    const bool host_carry = native_action == NativeCommand::resident_prop_host;
    const bool mindcore_carry = native_action == NativeCommand::resident_mindcore_carry;
    const bool mindcore_lease = native_action == NativeCommand::resident_mindcore_guest_lease;
    const bool tape_authority = native_action == NativeCommand::resident_tape_authority;
    const bool package_handoff = native_action == NativeCommand::resident_package_handoff;
    const bool sealed_package = native_action == NativeCommand::resident_sealed_package;
    const bool tape_project = native_action == NativeCommand::resident_tape_project;
    const bool tape_notice = native_action == NativeCommand::resident_tape_notice;
    const bool scientist_progress = native_action == NativeCommand::resident_scientist_progress;
    const bool cash_popup = native_action == NativeCommand::resident_cash_popup;
    const bool ladder_apply = native_action == NativeCommand::resident_ladder_apply;
    const bool guest_carry_arm = native_action == NativeCommand::resident_prop_arm;
    const bool guest_carry_refuse = native_action == NativeCommand::resident_prop_refuse;
    const bool resident_weather = resident_weather_command(native_action);
    const bool resident_spatial_cues = native_action == NativeCommand::resident_weapon_cues ||
        native_action == NativeCommand::resident_voice;
    const bool resident_avatar = native_action == NativeCommand::resident_avatar;
    if (avatar_ticket != resident_avatar) return 0;
    const bool resident_quest = resident_quest_command(native_action);
    const bool resident_shop_view = native_action == NativeCommand::resident_shop_view;
    const bool resident_shop_item = native_action == NativeCommand::resident_shop_item;
    const bool resident_escape = native_action == NativeCommand::resident_escape;
    const bool resident_wallet_sync = native_action == NativeCommand::resident_wallet_sync;
    const bool resident_wallet_report = native_action == NativeCommand::resident_wallet_report;
    const bool party_host = native_action == NativeCommand::resident_party_host;
    const bool party_guest = native_action == NativeCommand::resident_party_guest;
    const bool party_markers = native_action == NativeCommand::resident_party_markers;
    const bool resident_hurt = native_action == NativeCommand::resident_hurt;
    const bool wipe_host = native_action == NativeCommand::resident_wipe_host;
    const bool wipe_guest = native_action == NativeCommand::resident_wipe_guest;
    if ((party_host || wipe_host) && (!resident_party_enabled() || native_resident_owner != ResidentOwner::host)) return 0;
    if ((party_guest || party_markers || wipe_guest) &&
        (!resident_party_enabled() || native_resident_owner != ResidentOwner::guest)) return 0;
    const bool resident_reputation = native_action == NativeCommand::resident_reputation_project;
    if (reputation_ticket != resident_reputation || (resident_reputation && !resident_guest)) return 0;
    const bool rest_inspect = native_action == NativeCommand::resident_rest_inspect;
    const bool rest_apply = native_action == NativeCommand::resident_rest_apply;
    const bool resident_barter_catalog = native_action == NativeCommand::resident_barter_catalog;
    const bool resident_barter_exchange = native_action == NativeCommand::resident_barter_exchange;
    const bool resident_barter_view = native_action == NativeCommand::resident_barter_view;
    if (barter_ticket && !resident_barter_view) return 0;
    const bool sewer_guest = native_action == NativeCommand::resident_sewer_guest;
    const bool sewer_host = native_action == NativeCommand::resident_sewer_host;
    if (sewer_ticket && !sewer_guest) return 0;
    const bool resident_merchant = native_action == NativeCommand::resident_merchant;
    const bool resident_ammo_host = native_action == NativeCommand::resident_take_ammo_host;
    const bool resident_ammo_guest = native_action == NativeCommand::resident_take_ammo_guest;
    const bool inventory_apply = native_action == NativeCommand::inventory_apply;
    const bool inventory_capture = native_action == NativeCommand::inventory_capture;
    const bool resident_loot = resident_loot_command(native_action);
    if (inventory_ticket != inventory_apply || bag_frame_ticket != (native_action == NativeCommand::resident_bag_frame) ||
        bag_apply_ticket != (native_action == NativeCommand::resident_bag_apply) ||
        (matrix_body && native_action != NativeCommand::resident_matrix_stock)) return 0;
    if (native_action != NativeCommand::campaign_map_package &&
        ((resident_guest && !resident_guest_command(native_action) && !resident_clock && !resident_health
                          && !reload_fixture && !reload_project && !inventory_apply && !door_project && !door_preview_cancel &&
                          !resident_lockpick_project && !resident_loot
                          && !power_project && !power_release && !world_roster_project && !resident_weather && !resident_spatial_cues &&
                          !resident_avatar && !projectile_prop_ack &&
                          !resident_quest && !resident_shop_view &&
                          !resident_shop_item && !resident_ammo_guest && !resident_wallet_sync && !resident_escape && !resident_barter_view && !sewer_guest &&
                          !resident_reputation && !guest_carry_arm && !guest_carry_refuse && !mindcore_lease && !tape_project && !tape_notice && !cash_popup &&
                          !scientist_progress && !party_guest && !party_markers && !resident_hurt && !wipe_guest) ||
        (native_resident_owner == ResidentOwner::host && !resident_host_command(native_action) &&
            !host_guest_command(native_action) && !inventory_capture && !door_dispatch && !resident_lockpick && !resident_loot && !resident_select &&
            !resident_reload && !resident_layout && !resident_consumable && !resident_combat && !power_report &&
            !resident_quest && !resident_spatial_cues && !resident_avatar && !resident_merchant && !resident_ammo_host && !resident_wallet_report &&
            !resident_barter_catalog && !resident_barter_exchange && !sewer_host &&
            !rest_inspect && !rest_apply && !host_carry && !mindcore_carry &&
            !tape_authority && !package_handoff && !sealed_package && !scientist_progress &&
            !ladder_apply && !party_host && !wipe_host))) return 0;
    if (native_resident_owner == ResidentOwner::none && resident_host_command(native_action)) return 0;
    if (native_resident_owner != ResidentOwner::none || inventory_capture)
    {
        const bool header_only = inventory_apply || barter_ticket || reputation_ticket || avatar_ticket || bag_ticket || matrix_body ||
            quest_body || breakables_body || (resident_shop_view && shop_ticket);
        const auto parsed = parse_native_command(header_only ? header : request,
            native_field_limit(native_action));
        if (!parsed || (resident_clock && !parse_clock_command({parsed->values.data(), parsed->count}, native_action)) ||
            (resident_health && parsed->count < 9) ||
            (reload_fixture && parsed->count != 3) ||
            (reload_project && parsed->count != 17 && parsed->count != 21) ||
            (door_project && parsed->count < 5) || ((door_dispatch || door_preview_cancel) && parsed->count != 6) ||
            (resident_lockpick && parsed->count != 12) ||
            (resident_lockpick_project && (parsed->count < 5 || parsed->count > 7)) ||
            (resident_select && parsed->count != 6) ||
            (resident_reload && parsed->count != 7 && parsed->count != 8) ||
            (projectile_prop_ack && parsed->count != 6) ||
            ((resident_layout || resident_consumable) && parsed->count != 6) ||
            (resident_combat && parsed->count != (native_action == NativeCommand::resident_throwable ? 9 : 8)) ||
            (power_report && parsed->count != resident_power_report_fields) || (power_release && parsed->count != 5) ||
            (world_roster_project && parsed->count != 8) ||
            (native_action == NativeCommand::resident_breakables_project && ((parsed->values[7] == "@") != breakables_body)) ||
            (host_carry && !resident_prop_host_fields({parsed->values.data(), parsed->count})) ||
            (mindcore_carry && parsed->count != 12 && parsed->count != 13) ||
            (mindcore_lease && parsed->count != 6) ||
            (tape_authority && parsed->count != 10) || (tape_project && parsed->count != 8) ||
            (package_handoff && parsed->count < 7) ||
            (sealed_package && parsed->count != 10) ||
            (tape_notice && parsed->count != 6) ||
            (scientist_progress && parsed->count != 9) ||
            (ladder_apply && parsed->count != 12) ||
            ((party_host || party_guest) && parsed->count != party_projection_fields) ||
            (party_markers && parsed->count != 8) ||
            ((wipe_host || wipe_guest) && parsed->count != wipe_fields) ||
            (guest_carry_arm && parsed->count != 6) || (guest_carry_refuse && parsed->count != 3) ||
            (power_project && (parsed->count < 6 || parsed->count > 5 + resident_power_project_limit)) ||
            (resident_weather && !resident_weather_field_count(native_action, parsed->count)) ||
            (resident_spatial_cues && parsed->count < 6) || (resident_hurt && parsed->count != 14) ||
            (resident_avatar && parsed->count != 5) ||
            (resident_quest && !resident_quest_field_count(native_action, parsed->count)) ||
            (native_action == NativeCommand::resident_quest_project && ((parsed->values[4] == "body") != journal_body)) ||
            (native_action == NativeCommand::resident_board_view && parsed->values[1] == board_open_action &&
                ((parsed->values[5] == "@" && parsed->values[6] == "@") != board_body)) ||
            (resident_shop_view && !shop_view_field_count(parsed->values[1], parsed->count)) ||
            (resident_shop_item && !shop_item_field_count({parsed->values.data(), parsed->count})) ||
            (resident_merchant && !merchant_field_count(parsed->values[1], parsed->count)) ||
            (resident_escape && parsed->count != 7) ||
            (resident_wallet_sync && parsed->count != 11 && parsed->count != 12) ||
            (resident_wallet_report && parsed->count != 9) ||
            (resident_reputation && parsed->count != 7) ||
            (rest_inspect && parsed->count != 5) || (rest_apply && parsed->count != 8) ||
            (resident_barter_catalog && parsed->count != 6 && parsed->count != 7) ||
            (resident_barter_exchange && parsed->count != 11 && parsed->count != 12) ||
            (resident_barter_view && !barter_view_field_count(parsed->values[1], parsed->count)) ||
            (sewer_host && parsed->count != 9) || (sewer_guest && parsed->count != (sewer_ticket ? 7 : 8)) ||
            ((resident_ammo_host || resident_ammo_guest) && parsed->count != 9) ||
            (inventory_apply && parsed->count != 8) || (inventory_capture && parsed->count != 7)) return 0;
    }
    if (inventory_apply || barter_ticket || sewer_ticket || reputation_ticket || avatar_ticket || bag_ticket || matrix_body ||
        quest_body || breakables_body || (resident_shop_view && shop_ticket))
    {
        if (resident_shop_view && shop_ticket)
        {
            try { typed_body = std::make_shared<const std::string>(request.substr(header.size())); }
            catch (const std::exception&) { return 0; }
        }
        command.assign(header);
        typed_command_body = std::move(typed_body);
    }
    else if (large_catalog.empty()) command.assign(request);
    else command = std::move(large_catalog);
    active_ticket = ++last_ticket;
    state = State::queued;
    fast_header = classify_fast_header(command);
    fast_queued.store(fast_header.fields != 0, std::memory_order_release);
    native_queued.store(native_action, std::memory_order_release);
    return active_ticket;
}

extern "C" __declspec(dllexport) std::int32_t SilverfishBridgeWaitV1(std::int64_t ticket, std::uint32_t milliseconds)
{
    if (milliseconds > 120000) return -1;
    std::unique_lock lock(mutex);
    changed.wait_for(lock, std::chrono::milliseconds(milliseconds), [&] {
        return ticket != active_ticket || state == State::replied || state == State::too_large;
    });
    if (ticket != active_ticket || state == State::too_large) return -1;
    if (state == State::queued || state == State::taken)
    {
        // Retire the ticket while holding the same lock as claim_command.
        // A command cancelled here could not have reached a stock mutation.
        clear();
        return -2;
    }
    return state == State::replied ? static_cast<std::int32_t>(reply->size()) : 0;
}

extern "C" __declspec(dllexport) int SilverfishBridgeCopyV1(std::int64_t ticket, char* buffer, std::uint32_t size)
{
    if (!buffer) return 0;
    std::shared_ptr<const std::string> snapshot;
    {
        std::lock_guard lock(mutex);
        if (ticket != active_ticket || state != State::replied || size != reply->size()) return 0;
        snapshot = reply;
    }
    std::memcpy(buffer, snapshot->data(), size);
    return 1;
}

extern "C" __declspec(dllexport) void SilverfishBridgeCancelV1(std::int64_t ticket)
{
    std::lock_guard lock(mutex);
    if (ticket == active_ticket) clear();
}

namespace silverfish::local_bridge
{
    IsolatedTitleTickMark begin_isolated_title_tick()
    {
        const auto& sample = engine_profile;
        if (!sampling_isolated_work() || sample.early.micros <= 0 || sample.late.micros < sample.early.micros)
            return {};
        const auto start = tick_mark();
        return {sample.early.micros, start.micros, start.cycles};
    }

    void finish_isolated_title_tick(IsolatedTitleTickMark start)
    {
        auto& sample = engine_profile;
        if (!sampling_isolated_work() || !start.micros || start.frame_begin_us != sample.early.micros ||
            (sample.post.micros && sample.post.micros > start.micros)) return;
        const auto end = tick_mark();
        if (end.micros < start.micros || end.cycles < start.cycles) return;
        auto& phase = sample.post.micros ? sample.title_after_engine : sample.title_in_engine;
        phase.micros += end.micros - start.micros;
        phase.cycles += end.cycles - start.cycles;
    }

    bool publish_weapon_cue(std::string_view area, std::string_view record, int remaining_ms)
    {
        return enqueue_weapon_cue(area, record, remaining_ms);
    }

    void tick_native_title(RC::Unreal::UEngine* engine)
    {
        namespace title_startup = native_title_startup;
        namespace save = native_save_scope;
        namespace host = native_host_resume;
        namespace guest = native_guest_join;
        if (!RC::Unreal::IsInGameThreadRaw()) return;
        save::cleanup_retired_host_resume();
        if (dispatch_campaign_map_package()) return;
        if (tick_selectable_resident_title(engine)) return;
        {
            const steam_frame_timing::WorkTimer frame_work{steam_frame_timing::Work::resident_session};
            const IsolatedWorkTimer timer{engine_profile.max_resident_us};
            if (tick_native_resident_guest(engine) || tick_native_resident_host(engine)) return;
        }
        if (guest::ordinary_active())
        {
            if (guest::observation_due())
            {
                const auto title = title_startup::command_context(engine);
                guest::poll(title ? title->world : title_startup::command_world(engine), title);
            }
            return;
        }
        const bool retiring = native_title_retiring.load(std::memory_order_acquire);
        if (!retiring && !native_title_needs_status.load(std::memory_order_acquire) &&
            !title_command(native_queued.load(std::memory_order_acquire)) && !host::observation_due() &&
            !guest::observation_due()) return;
        if (retiring)
        {
            if (guest::active())
            {
                guest::close();
                const auto title = title_startup::command_context(engine);
                guest::poll(title ? title->world : title_startup::command_world(engine), title);
                if (guest::active()) return;
            }
            if (host::active())
            {
                const auto title = title_startup::command_context(engine);
                auto* world = title ? title->world : title_startup::command_world(engine);
                host::poll(world, title);
                host::close(world, title);
                if (host::active()) return;
            }
            const auto scope = save::selected_id();
            if (!scope.empty())
            {
                if (const auto input = title_startup::command_context(engine))
                    save::release_at_title(input->world, input->controller, scope);
                if (save::active()) save::clear();
            }
            native_title_retiring.store(false, std::memory_order_release);
            return;
        }
        NativeCommand action{};
        std::int64_t ticket{};
        std::string payload;
        {
            std::unique_lock lock(mutex, std::try_to_lock);
            if (!lock || !native_title_attached) return;
            action = native_queued.load(std::memory_order_relaxed);
            if (state == State::queued && title_command(action))
            {
                ticket = active_ticket;
                payload = command;
            }
        }
        const auto input = title_startup::command_context(engine);
        auto* world = input ? input->world : (host::active() || guest::active()) ? title_startup::command_world(engine) : nullptr;
        const bool host_changed = host::poll(world, input);
        const bool guest_changed = guest::poll(world, input);
        const auto next_sequence = native_title_sequence + 1;
        const auto rows = input ? native_title_entry::rows(*input, next_sequence) : std::nullopt;
        if (!ticket)
        {
            if (host_changed || guest_changed || (rows && rows->startup && native_title_needs_status.load(std::memory_order_relaxed)))
                publish_native_title_status(0, ++native_title_sequence, {}, rows, {});
            return;
        }

        const auto fields = parse_native_command(payload);
        if (!fields || !claim_native_command(ticket, action, true)) return;
        save::TitleResult result{false, false, "The stock title is unavailable"};
        const auto scope = fields->values[2];
        const bool menu_fixture = action == NativeCommand::title_menu_fixture;
        if (menu_fixture)
        {
            if (input && rows && rows->startup && !save::active() && !host::active() && !guest::active() &&
                native_title_startup::command_attachment_ready())
            {
                const bool accepted = native_title_menu::fixture_command(
                    std::span{fields->values}.subspan(2, fields->count - 2), *input);
                result = {accepted, false, accepted ? "Native title control verified" : "Native title control is unavailable"};
            }
        }
        else if (action == NativeCommand::host_capture)
            result = host::capture(world, scope, fields->values[3]);
        else if (action == NativeCommand::host_zone)
            result = host::change_zone(world, scope, fields->values[3], fields->values[4]);
        else if (action == NativeCommand::host_leave)
            result = host::leave(world, scope);
        else if (action == NativeCommand::guest_leave)
            result = guest::leave(world, input, scope, fields->values[3], fields->values[4]);
        else if (action == NativeCommand::guest_rejoin)
        {
            if (native_zone::cooked_campaign_world(fields->values[6]))
                result = guest::prepare_rejoin(world, scope, fields->values[3], fields->values[4],
                    fields->values[5], fields->values[6], loopback_port(fields->values[7]).value());
            else result = {false, false, "The requested campaign map is unavailable"};
        }
        else if (input && rows && rows->startup && !host::active() &&
            (!guest::active() || (action == NativeCommand::guest_join && guest::awaiting_rejoin())))
        {
            if (action == NativeCommand::host_resume)
            {
                if (native_zone::cooked_campaign_world(fields->values[4]))
                    result = host::begin(*input, scope, fields->values[3], fields->values[4], loopback_port(fields->values[5]).value());
                else result = {false, false, "The requested campaign map is unavailable"};
            }
            else if (action == NativeCommand::guest_join)
            {
                if (const auto plan = parse_native_guest_plan(*fields))
                {
                    if (native_zone::cooked_campaign_world(plan->start.map))
                        result = guest::begin(*input, scope, plan->start, plan->port);
                    else result = {false, false, "The requested campaign map is unavailable"};
                }
            }
            else result = action == NativeCommand::title_select ? save::select_at_title(input->world, scope)
                : save::release_at_title(input->world, input->controller, scope);
        }
        publish_native_title_status(ticket, ++native_title_sequence, fields->values[0], rows, result,
            menu_fixture && scope == "observe");
    }

    bool native_title_load(RC::Unreal::UWorld* source, std::wstring_view map, bool listen,
        std::wstring_view host, int port, RC::Unreal::UPendingNetGame* pending)
    {
        const bool game_thread = RC::Unreal::IsInGameThreadRaw();
        if (native_selectable_requested())
        {
            std::scoped_lock lock(mutex, status_mutex);
            if (native_resident_pending != ResidentOwner::none) detach_worker(true);
            else if (native_resident_title.last) status_frame.reset();
            native_resident_title = {};
        }
        if (game_thread && native_guest_join::active())
        {
            if (!native_guest_join::accept_load(source, map, listen, host, port, pending)) return false;
            native_session_exit_input::clear_guest();
            return true;
        }
        if (game_thread && native_host_resume::active())
            return native_host_resume::preserve_load(source, map, listen, pending || !host.empty());
        if (game_thread && native_host_resume::ordinary_active())
        {
            if (!native_host_resume::accept_ordinary_load(source, map, listen, pending || !host.empty())) return false;
            avatar_equipment::advance_local_consumable(nullptr);
            if (avatar_projection.world.Get() == source) clear_resident_avatar_projection();
            native_session_exit_input::clear_host();
            native_zone::clear_resident_host();
            clear_resident_stock_interactions();
            return true;
        }
        if (game_thread && native_stock_creator::active())
            return native_stock_creator::accept_load(source, map, listen, pending || !host.empty());
        {
            std::scoped_lock lock(mutex, status_mutex);
            if (native_selectable_requested() || native_resident_requested() != ResidentOwner::none)
            {
                native_resident_title_expiry = {};
                if ((native_resident_owner != ResidentOwner::none || native_resident_retiring) &&
                    native_save_scope::active()) return false;
                if (!coop_lua_registered && !native_title_attached && native_resident_owner == ResidentOwner::none)
                    status_frame.reset();
            }
            if (!native_title_attached && !native_title_retiring.load(std::memory_order_relaxed)) return true;
            detach_worker();
        }
        if (!game_thread) return true;
        native_host_resume::abandon();
        native_save_scope::clear();
        native_title_retiring.store(false, std::memory_order_release);
        return true;
    }

    void initialize()
    {
        std::lock_guard lock(mutex);
        runtime_initialized = true;
    }

    bool start_isolated_tick_sample(IsolatedTickMode mode)
    {
        if (!RC::Unreal::IsInGameThreadRaw() || coop_lua_registered ||
            !environment_enabled(L"SILVERFISH_COOP_HEADLESS") ||
            !environment_enabled(L"SILVERFISH_COOP_TITLE_FIXTURES") ||
            !environment_enabled(L"SILVERFISH_COOP_NATIVE_CROSSROADS_TRANSPORT_PROOF") ||
            engine_profile.active) return false;
#ifndef SILVERFISH_PRIVATE_NATURAL_GC
        if (mode == IsolatedTickMode::natural_collection) return false;
#endif
        std::vector<std::int64_t> intervals;
        intervals.reserve(4096);
#ifdef SILVERFISH_PRIVATE_NATURAL_GC
        namespace collection = silverfish::fixture::stock_collection_witness;
        RC::Unreal::FWeakObjectPtr sentinel;
        if (mode == IsolatedTickMode::natural_collection &&
            collection::make_sentinel(sentinel) != collection::SentinelResult::ready) return false;
#endif
        register_early_engine_tick_profile();
        if (!arm_engine_tick_profile()) return false;
#ifdef SILVERFISH_PRIVATE_NATURAL_GC
        if (mode == IsolatedTickMode::natural_collection)
            engine_profile.collection_witness.emplace(collection::FrameWitness{sentinel});
#endif
        if (mode != IsolatedTickMode::frame && mode != IsolatedTickMode::natural_collection)
        {
#ifdef SILVERFISH_PRIVATE_BLUEPRINT_TIMING
            if (silverfish::fixture::blueprint_dispatch_timing::arm(mode == IsolatedTickMode::script_dispatch_unfiltered))
                engine_profile.script_dispatch.emplace();
            else
#endif
            {
                engine_profile = {};
                stop_engine_tick_profile();
                return false;
            }
        }
        engine_profile.isolated_intervals = std::move(intervals);
        engine_profile.isolated_deadline = BridgeClock::now() + std::chrono::seconds{9};
        return true;
    }

    std::optional<IsolatedTickSample> finish_isolated_tick_sample()
    {
        if (!RC::Unreal::IsInGameThreadRaw() || engine_profile.isolated_deadline == BridgeClock::time_point{})
            return {};
        auto sample = std::exchange(engine_profile, {});
        stop_engine_tick_profile();
        auto& intervals = sample.isolated_intervals;
        if (intervals.empty() || sample.count != static_cast<std::int64_t>(intervals.size())) return {};
        std::ranges::sort(intervals);
        const auto percentile = [&](std::size_t ratio) {
            return intervals[(ratio * intervals.size() + 99) / 100 - 1];
        };
        const auto& longest = sample.longest;
        std::optional<IsolatedScriptSample> script_dispatch;
        std::optional<IsolatedCollectionSample> natural_collection;
#ifdef SILVERFISH_PRIVATE_BLUEPRINT_TIMING
        if (sample.script_dispatch)
        {
            script_dispatch = std::move(sample.script_dispatch);
            script_dispatch->longest_frame = longest.script_dispatch;
            script_dispatch->longest_engine_frame = sample.longest_engine_tick.script_dispatch;
        }
#endif
#ifdef SILVERFISH_PRIVATE_NATURAL_GC
        if (sample.collection_witness) natural_collection = sample.collection_sample;
#endif
        return IsolatedTickSample{sample.count, percentile(50), percentile(99), longest.micros,
            sample.longest_pre_tick.pre_micros, sample.longest_engine_tick.engine_micros, sample.viewport_frames,
            longest.engine_micros, longest.between_micros, sample.max_resident_us, sample.max_dispatch_us,
            sample.max_crate_roll_us, sample.max_crate_receipt_us, sample.crate_open, sample.crate_roll_dispatched_early,
            GetCurrentProcessId(), GetCurrentThreadId(), sample.first_frame_begin_us, sample.last_frame_end_us,
            longest.sequence, longest.begin_us, longest.begin_us + longest.micros,
            longest.viewport_calls, longest.viewport_micros,
            longest.cycles, longest.pre_cycles, longest.engine_cycles, longest.between_cycles, longest.viewport_cycles,
            longest.title_in_engine.micros, longest.title_after_engine.micros,
            longest.title_in_engine.cycles, longest.title_after_engine.cycles, std::move(script_dispatch),
            std::move(natural_collection)};
    }

    void append_status_text(std::string& row, std::string_view text)
    {
        append_status_field(row, text);
    }

    void append_status_number(std::string& row, double value)
    {
        std::array<char, 64> buffer;
        row.append(number_field(value, buffer));
    }

    void install_native_dispatch()
    {
        if (native_dispatch_hook != Hooks::ERROR_ID ||
            !environment_enabled(L"SILVERFISH_COOP_RESIDENT_TITLE") ||
            !environment_enabled(L"SILVERFISH_COOP_INSTALLED_TITLE") ||
            !environment_enabled(L"SILVERFISH_COOP_NATIVE_ZONE")) return;
        native_dispatch_hook = Hooks::RegisterEngineTickPreCallback(
            [](auto&, RC::Unreal::UEngine* engine, float, bool) {
                auto& frames = silverfish::steam_frame_timing::collector;
                const bool capture = frames.begin_dispatch();
                const IsolatedWorkTimer timer{engine_profile.max_dispatch_us};
                dispatch_native_command(engine);
                if (capture) frames.end_dispatch();
            },
            {false, false, STR("SilverfishCoopNative"), STR("Dispatch qualified local gameplay commands")});
        native_dispatch_installed.store(native_dispatch_hook != Hooks::ERROR_ID, std::memory_order_release);
        if (native_dispatch_hook != Hooks::ERROR_ID) native_host_weather::install_hooks();
        if (native_dispatch_hook != Hooks::ERROR_ID) native_player_callouts::install_hooks();
        if (native_dispatch_hook != Hooks::ERROR_ID) native_guest_hurt::install_hooks();
        if (native_dispatch_hook != Hooks::ERROR_ID) journal::install_photo_hooks();
        if (native_dispatch_hook != Hooks::ERROR_ID)
            native_prop_settlement_hook = Hooks::RegisterEngineTickPostCallback(
                [](auto&, RC::Unreal::UEngine* engine, float, bool) {
                    namespace props = silverfish::native_stock_prop_motion;
                    // A client travel can replace the viewport between two
                    // roster samples. Remount the opaque fade before drawing.
                    if (silverfish::native_guest_join::travel_cover_pending())
                    {
                        const auto current = silverfish::native_title_startup::command_context(engine);
                        silverfish::native_guest_join::refresh_travel_cover(current ? current->world :
                            silverfish::native_title_startup::command_world(engine), current ? current->controller : nullptr);
                    }
                    if (props::guest_rests_pending())
                        props::settle_guest_after_physics(silverfish::native_title_startup::command_world(engine));
                    if (silverfish::native_anomaly_fields::ordinary_throw_preview_pending())
                        silverfish::native_anomaly_fields::advance_ordinary_throw_preview(
                            silverfish::native_title_startup::command_world(engine));
                    if (avatar_equipment::local_consumable_pending())
                        avatar_equipment::advance_local_consumable(native_host_resume::ordinary_active() ?
                            silverfish::native_title_startup::command_world(engine) : nullptr);
                }, {false, false, STR("SilverfishCoopNative"), STR("Settle props and local item presentation after physics")});
    }

    void uninstall_native_dispatch()
    {
        native_dispatch_installed.store(false, std::memory_order_release);
        {
            std::lock_guard lock(mutex);
            native_queued.store(NativeCommand::none, std::memory_order_release);
        }
        if (native_dispatch_hook != Hooks::ERROR_ID) Hooks::UnregisterCallback(native_dispatch_hook);
        native_dispatch_hook = Hooks::ERROR_ID;
        if (native_prop_settlement_hook != Hooks::ERROR_ID) Hooks::UnregisterCallback(native_prop_settlement_hook);
        native_prop_settlement_hook = Hooks::ERROR_ID;
        silverfish::native_stock_prop_motion::clear_ordinary_guest();
        native_host_weather::uninstall_hooks();
        native_guest_hurt::uninstall_hooks();
        native_player_callouts::uninstall_hooks();
        native_stock_footsteps::uninstall_hooks();
        resident_critter::uninstall_hooks();
        clear_resident_avatar_projection();
        journal::uninstall_photo_hooks();
        native_guest_world_view::clear();
        native_guest_lightning::clear_ordinary(nullptr);
        board_view::clear();
        journal::clear();
        native_stock_creator::uninstall_hooks();
        native_stock_door::shutdown();
    }

    static bool queue_input_record(std::string record, std::size_t crate_press_size, bool* crate_outcome_queued
#ifdef SILVERFISH_PRIVATE_CRATE_INPUT_TIMING
        , std::uint64_t crate_sequence
#endif
        )
    {
        std::lock_guard lock(mutex);
        const bool resident_crate_outcome = crate_press_size && crate_outcome_input_enabled &&
            native_resident_owner == ResidentOwner::guest && !coop_lua_registered &&
            record.size() <= crate_outcome_input_limit;
        if (crate_press_size && !resident_crate_outcome) record.resize(crate_press_size);
        const bool resident_container = native_resident_owner == ResidentOwner::guest && !coop_lua_registered &&
            record.starts_with(resident_personal_consumable_input) &&
            std::string_view(record).substr(record.rfind('\t') + 1).starts_with("kit|");
        const auto layout_body = std::string_view(record).substr(record.rfind('\t') + 1);
        const bool resident_large_layout = native_resident_owner == ResidentOwner::guest && !coop_lua_registered &&
            record.starts_with("native-resident-inventory-layout\t") &&
            (layout_body.starts_with("stash|") || layout_body.starts_with("pack|") || layout_body.starts_with("bench|"));
        const bool resident_drop = !coop_lua_registered &&
            ((native_resident_owner == ResidentOwner::guest && record.starts_with("native-resident-inventory-drop-guest\t")) ||
             (native_resident_owner == ResidentOwner::host && (record.starts_with("native-resident-inventory-drop-host\t") ||
                record.starts_with("native-resident-enemy-drop-host\t") ||
                record.starts_with("native-resident-buried-drop-host\t"))));
        const bool resident_note = native_resident_owner == ResidentOwner::guest && !coop_lua_registered &&
            record.starts_with("native-resident-stock-dialogue\t") && layout_body.starts_with("!note|");
        const bool resident_reload_result = native_resident_owner == ResidentOwner::guest && !coop_lua_registered &&
            record.starts_with("native-resident-weapon-reload-result\t");
        const bool resident_melee_contact = native_resident_owner == ResidentOwner::guest && !coop_lua_registered &&
            record.starts_with("native-resident-melee-contact\t");
        const auto limit = resident_drop ? resident_drop_input_limit : resident_container ? resident_item_use_limit :
            resident_note ? silverfish::native_stock_quest_journal::note_report_limit + 1024 :
            resident_melee_contact ? resident_melee_frame_limit :
            resident_reload_result ? silverfish::native_guest_item::resident_reload_body_limit + 1024 :
            resident_large_layout ? silverfish::native_guest_item::resident_stash_report_limit + 1024 :
            resident_crate_outcome || (crate_outcome_input_enabled && record.starts_with("loot-crate-open\t"))
            ? crate_outcome_input_limit : input_limit;
        if (!attached || record.empty() || record.size() > limit || input.size() >= input_capacity) return false;
        input.emplace_back(std::move(record));
        resident_crate_input_wake.published(input.back());
#ifdef SILVERFISH_PRIVATE_CRATE_INPUT_TIMING
        if (resident_crate_outcome && crate_sequence)
        {
            auto& timing = silverfish::fixture::stock_crate_input_timing::sample;
            if (timing.sequence == crate_sequence && !timing.enqueued_us)
                timing.enqueued_us = silverfish::fixture::stock_crate_input_timing::now_us();
        }
#endif
        if (crate_outcome_queued) *crate_outcome_queued = resident_crate_outcome;
        return true;
    }

    bool queue_input(std::string record)
    {
        return queue_input_record(std::move(record), 0, nullptr);
    }

    void register_lua(RC::LuaMadeSimple::Lua& lua)
    {
        {
            std::scoped_lock lock(mutex, status_mutex);
            coop_lua_registered = true;
            native_resident_title_expiry = {};
            if (native_resident_owner != ResidentOwner::none || native_resident_pending != ResidentOwner::none)
                detach_worker(true);
            else if (native_resident_title.last)
            {
                native_resident_title = {};
                status_frame.reset();
            }
        }
        silverfish::native_world_scene::register_lua(lua);
        silverfish::native_title_menu::register_lua(lua);
        lua.register_function("SilverfishFindObjectByPath", find_object_by_path);
        lua.register_function("SilverfishReadNativeSessionPawn", read_session_pawn);
        lua.register_function("SilverfishObserveNativeSession", observe_native_session);
        lua.register_function("SilverfishActivateLocalBridgeDriver", activate_script_driver);
        lua.register_function("SilverfishTakeNativeResidentLifecycle", take_resident_guest_event);
        lua.register_function("SilverfishTakeLocalBridgeCommand", take);
        lua.register_function("SilverfishClaimLocalBridgeCommand", claim_command);
        lua.register_function("SilverfishMakeFastLocalBridgeCallback", make_fast_command_callback);
        lua.register_function("SilverfishTakeFastLocalBridgeCommand", take_fast_command);
        lua.register_function("SilverfishLocalBridgeStashBodyLimit", stash_body_limit);
        lua.register_function("SilverfishFormatLocalStatusRow", format_status_row<true>);
        lua.register_function("SilverfishPublishLocalBridgeReply", publish);
        lua.register_function("SilverfishPublishLocalBridgeStatus", publish_status);
        lua.register_function("SilverfishPublishLocalBridgeStatusRows", publish_status_rows);
        lua.register_function("SilverfishPublishLocalBridgeReplyRows", publish_reply_rows);
        lua.register_function("SilverfishEnqueueLocalBridgeInput", enqueue_input);
        lua.register_function("SilverfishTakeLocalPropPoses", take_prop_poses);
        lua.register_function("SilverfishPublishLocalPropPose", publish_local_prop_pose);
        lua.register_function("SilverfishPublishStockLootMotion", publish_stock_loot_motion);
        lua.register_function("SilverfishPublishLocalWeaponCue", publish_script_weapon_cue);
        lua.register_function("SilverfishClearLocalWeaponCues", clear_local_weapon_cues);
        lua.register_function("SilverfishPublishLocalAvatarPose", publish_avatar_pose);
        lua.register_function("SilverfishTakeRemoteAvatarPoses", take_avatar_poses);
        lua.register_function("SilverfishTakeRemoteFootsteps", take_remote_footsteps);
        lua.register_function("SilverfishReadLocalNativeEventsHeartbeat", read_native_events_heartbeat);
        lua.register_function("SilverfishReadLocalStockBoardHeartbeat", read_stock_board_heartbeat);
        lua.register_function("SilverfishReadLocalHostDigHeartbeat", read_host_dig_heartbeat);
        lua.register_function("SilverfishReadLocalNativeZoneHeartbeat", read_zone_heartbeat);
        lua.register_function("SilverfishReadLocalNativeZoneRoster", read_zone_roster);
        lua.register_function("SilverfishReadLocalGuestInteractionLease", read_guest_interaction_lease);
        if (timing_fixture_enabled())
        {
            lua.register_function("SilverfishReadFastLocalBridgeProfile", read_fast_profile);
            lua.register_function("SilverfishReadNativeBridgeLifecycle", read_runtime_lifecycle);
            lua.register_function("SilverfishReadNativeClockDispatchProfile", read_clock_dispatch_profile);
            lua.register_function("SilverfishReadNativeHealthDispatchProfile", read_health_dispatch_profile);
            lua.register_function("SilverfishProbeNativeHealthDispatch", probe_native_health_dispatch);
            lua.register_function("SilverfishFormatNativeSessionStatusRows", format_native_session_status_rows);
            lua.register_function("SilverfishBridgeProfileStamp", profile_stamp);
            register_early_engine_tick_profile();
            lua.register_function("SilverfishBeginEngineTickProfile", begin_engine_tick_profile);
            lua.register_function("SilverfishWitnessEngineTickProfile", witness_engine_tick_profile);
            lua.register_function("SilverfishFinishEngineTickProfile", finish_engine_tick_profile);
            lua.register_function("SilverfishFormatLocalStatusRowUncached", format_status_row<false>);
            lua.register_function("SilverfishFormatLocalStatusRowWithLuaNumbers", format_status_row<true, false>);
        }
    }

    void release_script_driver()
    {
        {
            std::scoped_lock lock(mutex, status_mutex);
            script_driver_ready = false;
            coop_lua_registered = false;
            detach_worker(true);
            fast_actions.clear();
        }
        stop_engine_tick_profile();
    }

    void stop()
    {
        {
            std::scoped_lock lock(mutex, status_mutex);
            runtime_initialized = false;
            script_driver_ready = false;
            coop_lua_registered = false;
            resident_status_enabled = false;
            detach_worker(true);
            fast_actions.clear();
        }
        stop_engine_tick_profile();
    }
}

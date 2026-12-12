cmake_minimum_required(VERSION 3.22)
project(SilverfishCoopNative LANGUAGES CXX)

set(SILVERFISH_UE4SS_SOURCE_DIR "" CACHE PATH "Path to the UE4SS v4.0.0 source checkout")
if(NOT TARGET UE4SS)
    if(NOT EXISTS "${SILVERFISH_UE4SS_SOURCE_DIR}/deps/first/Unreal/include/Unreal/Hooks.hpp")
        message(FATAL_ERROR "Set SILVERFISH_UE4SS_SOURCE_DIR to the v4.0.0 checkout with its pinned submodules.")
    endif()
    add_subdirectory("${SILVERFISH_UE4SS_SOURCE_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/ue4ss")
endif()

add_library(SilverfishCoopNative SHARED
    native_death.cpp anomaly_fields.cpp authored_pickup.cpp bag_projection.cpp black_stone.cpp broker_input.cpp broker_menu.cpp dream_travel.cpp
    campaign_npc.cpp enemy_loot.cpp stock_enemy_drops.cpp finite_shop.cpp flood_jammer.cpp lenny_quest.cpp fresh_clock.cpp quest_rewards.cpp borough_barter.cpp
    guest_armor.cpp guest_clock.cpp guest_consumable.cpp guest_health.cpp guest_hurt.cpp guest_item.cpp guest_join.cpp guest_lightning.cpp guest_melee.cpp guest_movement.cpp guest_npc.cpp guest_primary_input.cpp guest_regen.cpp guest_reload_input.cpp guest_reload_view.cpp guest_sickness.cpp guest_world_view.cpp
    interaction_input.cpp critter_view.cpp resident_critter.cpp inventory_census.cpp inventory_wipe.cpp local_bridge.cpp loot_catalog.cpp session_observation.cpp
    guest_stack_drop.cpp guest_drop_projection.cpp
    guest_storm_ambience.cpp
    inventory_view.cpp item_roundtrip.cpp kill_volume.cpp electronic_locker.cpp loot_crate_input.cpp loot_escrow.cpp resident_mushrooms.cpp mindcore_input.cpp mosby_station_input.cpp
    mindcore.cpp mindcore_carry.cpp datasilo_lift.cpp datasilo_door.cpp nothing_return.cpp pickup.cpp save_copy.cpp save_scope.cpp shared_loot.cpp shop_view.cpp
    host_landmine.cpp host_dig.cpp host_invitation_clipboard.cpp host_weather.cpp host_travel.cpp host_resume.cpp host_guest_save.cpp session_exit_input.cpp listener_bind.cpp
    npc_barter_view.cpp resident_barter.cpp resident_sewer.cpp resident_party_view.cpp stock_board_contract.cpp stock_board_view.cpp stock_quest_journal.cpp
    player_callouts.cpp resident_avatar_appearance.cpp resident_avatar_view.cpp resident_avatar_equipment.cpp
    resident_avatar_motion.cpp stock_footsteps.cpp
    stock_creator.cpp stock_creator_fixture.cpp stock_door.cpp stock_guest_editor.cpp stock_guest_profile.cpp stock_power.cpp stock_prop_motion.cpp stock_guest_prop_carry.cpp stock_host_guest_prop.cpp stock_reputation.cpp stock_rest.cpp
    subway_valve.cpp title_entry.cpp title_form_exchange.cpp title_guest_creator.cpp title_menu.cpp title_startup.cpp title_surface.cpp
    transport_items.cpp world_scene.cpp zone_exit.cpp)
target_compile_features(SilverfishCoopNative PRIVATE cxx_std_23)
target_link_libraries(SilverfishCoopNative PRIVATE UE4SS)
include(release_provenance.cmake)
silverfish_release_provenance(SilverfishCoopNative gameplay)
if(MSVC)
    target_link_options(SilverfishCoopNative PRIVATE "/PDBALTPATH:SilverfishCoopNative.pdb")
endif()
set_target_properties(SilverfishCoopNative PROPERTIES
    OUTPUT_NAME main
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/$<CONFIG>/SilverfishCoopNative"
)

option(SILVERFISH_BUILD_EMBEDDED_RUNTIME "Build the packaged Python host alongside the gameplay DLL" OFF)
if(SILVERFISH_BUILD_EMBEDDED_RUNTIME)
    add_subdirectory(embedded_runtime)
endif()

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace RC::LuaMadeSimple
{
    class Lua;
}

namespace RC::Unreal
{
    class AActor;
    class UWorld;
}

namespace silverfish::session_observation { struct HostRoster; struct Snapshot; }

namespace silverfish::native_zone
{
    struct ExitRequest
    {
        std::int64_t ticket{};
        std::string source, destination, entrance, actor, kind;
        std::optional<std::int32_t> travel_time_step;
        std::string arrival_actor, arrival_entrance;
    };

    // Borrow the exact admitted host roster for the current game-thread call.
    bool configure_resident_host(const session_observation::HostRoster& roster, std::string_view scope);
    bool publish_resident_request();
    void append_runtime_walls(std::string& frame);
    bool apply_runtime_walls(RC::Unreal::UWorld* world, std::string_view visit, std::string_view shapes);
    std::optional<ExitRequest> resident_request(RC::Unreal::UWorld* world, std::string_view scope, std::int64_t ticket);
    bool release_resident_request(RC::Unreal::UWorld* world, std::string_view scope, std::int64_t ticket);
    void clear_resident_host();
    void clear_resident_guest();

    struct DreamGuard
    {
        bool ready{};
        std::string actor;
        std::string_view status;
        bool early_requested{};
    };

    std::optional<DreamGuard> observe_resident_dream(const session_observation::Snapshot& snapshot,
        std::string_view save_scope);

    struct SlateFormation
    {
        std::uint64_t adjustments{};
        std::size_t enrolled{};
        std::string_view detail;
    };

    std::optional<SlateFormation> observe_resident_slate(const session_observation::HostRoster& roster,
        std::string_view save_scope);

    // Qualify a campaign destination against the installed cooked Asset Registry on the game thread.
    bool cooked_campaign_world(std::string_view package);
    std::string_view cooked_campaign_world_status(std::string_view package);
    std::optional<std::string> creator_destination(std::string_view target);
    RC::Unreal::UWorld* gameplay_world_for_actor(RC::Unreal::AActor* actor);
    bool visible_actor_level(RC::Unreal::AActor* actor, RC::Unreal::UWorld* world);
    bool loaded_actor_level(RC::Unreal::AActor* actor, RC::Unreal::UWorld* world);
    bool streamed_level_loaded(RC::Unreal::UWorld* world, std::string_view package);
    bool streamed_level_visible(RC::Unreal::UWorld* world, std::string_view package);
    bool registered_streamed_actor_unavailable(RC::Unreal::UWorld* world, std::string_view path);
    RC::Unreal::AActor* find_level_actor(RC::Unreal::UWorld* world, std::string_view path);
    RC::Unreal::AActor* find_streamed_level_actor(RC::Unreal::UWorld* world, std::string_view path, bool visible = true);
    void install_hooks();
    void uninstall_hooks();
    void register_lua(RC::LuaMadeSimple::Lua& lua);
    void clear_scope();
}

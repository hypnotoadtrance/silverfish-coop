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

namespace RC::Unreal { struct FFrame; class UFunction; class UObject; class UWorld; }

namespace silverfish::native_loot_crate_input
{
    inline constexpr std::size_t max_crate_identity = 896;

    struct ResidentLockpick
    {
        std::uint64_t sequence{};
        std::string actor, guid;
        int before{}, spent{};
        bool unlocked{}, hinged{};
    };

    std::optional<ResidentLockpick> peek_resident_lockpick(RC::Unreal::UObject* pawn);
    void consume_resident_lockpick(std::uint64_t sequence);

    // The caller verifies the host seat and exact admitted guest save.
    std::string settle_resident_lockpick(RC::Unreal::UWorld* world, RC::Unreal::UObject* pawn,
        RC::Unreal::UObject* save, std::string_view operation, std::string_view actor, std::string_view guid,
        bool unlocked, int before, bool spent, bool hinged);

    void append_host_crate_unlocks(std::string& frame, RC::Unreal::UWorld* world, std::string_view area);
    void append_guest_unlock_generation(std::string& frame, RC::Unreal::UWorld* world, std::string_view area);
    bool project_resident_crate_unlock(RC::Unreal::UWorld* world, RC::Unreal::UObject* pawn,
        std::string_view identity);
    void project_opened_crate_unlock(RC::Unreal::UWorld* world, RC::Unreal::UObject* crate);
    bool apply_detached_crate_unlock(RC::Unreal::UWorld* world, RC::Unreal::UObject* crate);

    void observe_hinged_pick(RC::Unreal::UObject* actor);
    void observe_hinged_unlock_before_latch(RC::Unreal::UWorld* world, RC::Unreal::UObject* door);
    void observe_latch_relock(RC::Unreal::UWorld* world, RC::Unreal::UObject* door);
    enum class ToolCall { event, internal, script };
    bool begin_blowtorch_use(RC::Unreal::UObject* actor, RC::Unreal::UFunction* method, const void* args,
        ToolCall route, const RC::Unreal::FFrame* frame);
    bool finish_blowtorch_use(RC::Unreal::UObject* actor, RC::Unreal::UFunction* method, bool prevented,
        ToolCall route, const RC::Unreal::FFrame* frame);
    bool consume_vehicle_pry(RC::Unreal::UObject* crate, RC::Unreal::UObject* pawn);
    bool consume_guest_vehicle_pry(RC::Unreal::UObject* crate, RC::Unreal::UObject* pawn);
    bool consume_guest_open(RC::Unreal::UObject* crate, RC::Unreal::UObject* pawn, std::uint64_t sequence);
    void install_hooks();
    void uninstall_hooks();
    void register_lua(RC::LuaMadeSimple::Lua& lua);
    void clear_scope();
}

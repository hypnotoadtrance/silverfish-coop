#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace RC::LuaMadeSimple { class Lua; }
namespace RC::Unreal { class UObject; class UFunction; struct FFrame; }

namespace silverfish::native_guest_sickness
{
    struct SicknessSnapshot
    {
        std::int32_t guest_sickness{}, host_sickness{};
        bool guest_found{}, host_found{};
        int infect_reads{}, infect_writes{};
    };

    bool read_exact(RC::Unreal::UObject* pawn, RC::Unreal::UObject* detached, RC::Unreal::UObject* stock,
                    SicknessSnapshot& out);
    bool read_passive_amplification(RC::Unreal::UObject* save, std::int32_t& bonus);
    bool food_infection(RC::Unreal::UObject* pawn, RC::Unreal::UObject* detached, RC::Unreal::UObject* stock,
                        std::int32_t dose, std::int32_t& sickness, bool apply);
    bool barter_psy(RC::Unreal::UObject* pawn, RC::Unreal::UObject* detached, RC::Unreal::UObject* stock,
                    std::int32_t amount, bool apply);
    bool project_vital_flags(RC::Unreal::UObject* private_save,
        const std::array<std::optional<std::int32_t>, 3>& values);

    struct ResidentTick { std::uint64_t sequence{}; std::string body; };
    void observe_local_tick(RC::Unreal::UObject* pawn, RC::Unreal::UObject* save,
        std::string_view session, std::string_view visit);
    void retire_local_tick();
    const ResidentTick* pending_local_tick();
    void consume_local_tick(std::uint64_t sequence);
    void note_local_sickness_damage(RC::Unreal::UObject* pawn, RC::Unreal::UFunction* function,
        RC::Unreal::FFrame* frame);
    std::string_view apply_detached_tick(RC::Unreal::UObject* pawn, RC::Unreal::UObject* detached,
        RC::Unreal::UObject* stock, std::string_view body);

    void observe_resident(RC::Unreal::UObject* pawn, RC::Unreal::UObject* detached, RC::Unreal::UObject* stock);
    void retain_resident(std::span<RC::Unreal::UObject* const> pawns);
    void install_hooks();
    void uninstall_hooks();
    void clear_scope();
    void register_lua(RC::LuaMadeSimple::Lua& lua);
}

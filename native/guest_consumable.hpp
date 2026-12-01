#pragma once

#include "loot_escrow.hpp"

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
    class UClass;
    class UObject;
}

namespace silverfish::session_observation { struct Snapshot; }
namespace silverfish::native_guest_join { struct OrdinaryVisit; }

namespace silverfish::native_guest_consumable
{
    bool qualifies_personal_consumable(RC::Unreal::UClass* type);
    bool qualifies_resident_personal_consumable(RC::Unreal::UClass* type);
    std::string apply_detached_personal_use(RC::Unreal::UObject* pawn, RC::Unreal::UObject* guest,
        RC::Unreal::UObject* host, std::string_view body);
    std::string apply_detached_mail_use(RC::Unreal::UObject* pawn, RC::Unreal::UObject* guest,
        RC::Unreal::UObject* host, std::string_view body);
    bool qualifies_starter_bag(RC::Unreal::UClass* type);
    struct ResidentCookedMeal
    {
        std::uint64_t sequence;
        std::string body;
    };
    // The caller supplies the already qualified, current ordinary guest visit.
    std::optional<ResidentCookedMeal> observe_resident_cooked_meal(const session_observation::Snapshot& guest,
        const native_guest_join::OrdinaryVisit& visit);
    std::uint64_t resident_cooked_meal_sequence(std::string_view session, std::string_view visit);
    void consume_resident_cooked_meal(std::uint64_t sequence);
    void retire_resident_cooked_meals();

    struct CookedMealResult
    {
        std::string_view status;
        double food{}, health{}, regen{};
        int fatigue{}, intox{};
    };
    CookedMealResult apply_detached_cooked_meal(RC::Unreal::UObject* pawn, RC::Unreal::UObject* guest,
        RC::Unreal::UObject* host, std::string_view body);

    bool qualifies_mail_package(RC::Unreal::UClass* type);
    bool qualifies_missing_contact_package(RC::Unreal::UClass* type);
    struct SealedResult
    {
        std::string status;
        std::vector<loot_escrow::StockRow> awards;
        int wallet{}, reputation{};
    };
    SealedResult open_resident_sealed_package(RC::Unreal::UObject* pawn, RC::Unreal::UObject* recipient,
        RC::Unreal::UObject* stock, std::string_view guid, int quantity, bool confirmed);
    bool qualifies_stock_container(RC::Unreal::UClass* type);
    void install_hooks();
    void uninstall_hooks();
    void register_lua(RC::LuaMadeSimple::Lua& lua);
}

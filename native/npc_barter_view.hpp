#pragma once

#include <Unreal/Hooks/Hooks.hpp>

#include <cstdint>
#include <string>
#include <string_view>

namespace RC::Unreal { class UObject; class UFunction; class UWorld; }
namespace silverfish::borough_barter { struct NpcBarterCatalog; struct NpcBarterResult; }
namespace silverfish::session_observation { struct Snapshot; }

namespace silverfish::native_npc_barter_view
{
    // Call on the game thread from the enabled Lua-free guest status path.
    void observe(const session_observation::Snapshot& snapshot);
    // The resident wallet must already have projected the authoritative cash balance.
    // Empty means the typed catalog was displayed on the same stock widget.
    std::string_view apply_catalog(RC::Unreal::UWorld* world, std::string_view session, std::string_view visit,
        std::string_view scope, std::uint64_t opened, std::string_view owner,
        const borough_barter::NpcBarterCatalog& catalog);
    // Successful settlement requires a fresh catalog before the same stock widget is enabled again.
    std::string_view apply_exchange(RC::Unreal::UWorld* world, std::string_view session, std::string_view visit,
        std::string_view scope, std::uint64_t opened, std::uint64_t confirmation, std::string_view owner,
        std::string_view stock_id, const borough_barter::NpcBarterResult& result);
    std::string_view refuse_exchange(RC::Unreal::UWorld* world, std::string_view session, std::string_view visit,
        std::string_view scope, std::uint64_t opened, std::uint64_t confirmation, std::string_view owner, bool busy = false);
    std::string rows(RC::Unreal::UWorld* world);
    std::string take_event(RC::Unreal::UWorld* world);
    void intercept(RC::Unreal::Hook::TCallbackIterationData<void>& iteration,
        RC::Unreal::UObject* receiver, RC::Unreal::UFunction* function);
    void clear_ordinary(RC::Unreal::UWorld* world = nullptr);
}

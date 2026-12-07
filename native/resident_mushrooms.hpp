#pragma once

#include "loot_escrow.hpp"

#include <string>
#include <string_view>

namespace RC::Unreal { class AActor; class UObject; class UWorld; }
namespace silverfish::session_observation { struct Snapshot; }

namespace silverfish::resident_mushrooms
{
    // The caller owns the current ordinary host visit. Existing stock patches
    // grow in that world and canonical records remain in the stock Save.
    void append_host(std::string& frame, const session_observation::Snapshot& host);
    void observe_patch(RC::Unreal::AActor* patch);
    loot_escrow::ClaimResult claim(RC::Unreal::UWorld* world, RC::Unreal::UObject* pawn, RC::Unreal::UObject* save,
        RC::Unreal::UObject* canonical, std::string_view source, std::string_view class_path);
    void clear();
}

#pragma once

#include <optional>

namespace RC::Unreal { class UObject; }

namespace silverfish::native_guest_movement
{
    std::optional<bool> sprinting(RC::Unreal::UObject* pawn);
    bool apply_resident_sprint(RC::Unreal::UObject* pawn, RC::Unreal::UObject* save,
        RC::Unreal::UObject* stock, bool requested);
    void install_hooks();
    void uninstall_hooks();
}

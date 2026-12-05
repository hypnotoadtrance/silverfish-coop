#pragma once

#include "stock_creator.hpp"

#include <optional>
#include <string_view>

namespace silverfish::native_stock_guest_profile
{
    enum class Route { stock, custom, preset };

    std::optional<std::string> character_name(RC::Unreal::UObject* save);

    // Read a qualified stock SaveGame on the game thread. The resulting fields
    // use the existing character appearance and starting-profile wire formats.
    std::optional<native_stock_creator::GuestChoice> encode(RC::Unreal::UObject* save, std::string_view recipe,
        std::string_view confirmed_name = {});

    // Read the exact stock editor's selected starting kit or preset. The caller
    // owns the editor and its temporary SaveGame through this observation.
    std::optional<native_stock_creator::GuestChoice> capture(RC::Unreal::UObject* editor,
        RC::Unreal::UObject* save, Route route = Route::stock, std::string_view confirmed_name = {});

    // Materialize the authenticated stock creation choices in a fresh, detached save.
    bool install_fresh(RC::Unreal::UObject* save, RC::Unreal::UObject* game_instance, std::string_view name,
        std::string_view appearance, std::string_view profile);
}

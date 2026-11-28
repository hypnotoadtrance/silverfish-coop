#pragma once

#include <optional>
#include <string>
#include <string_view>

namespace RC::Unreal { class UObject; }

namespace silverfish::native_stock_guest_editor
{
    // The caller owns the current guest creator and its borrowed stock editor.
    bool configure(RC::Unreal::UObject* editor);
    bool campaign_controls_locked(RC::Unreal::UObject* editor);
    bool set_name(RC::Unreal::UObject* editor, std::string_view value);
    std::optional<std::string> read_name(RC::Unreal::UObject* editor);
}

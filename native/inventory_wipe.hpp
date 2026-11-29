#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace RC::LuaMadeSimple
{
    class Lua;
}

namespace RC::Unreal { class UWorld; }
namespace silverfish::native_resident_party_view { struct Target; }

namespace silverfish::inventory_wipe
{
    void install_screen_hooks();
    void uninstall_screen_hooks();
    void register_lua(RC::LuaMadeSimple::Lua& lua);

    enum class KeepPolicy { selectable, locked, excluded };

    struct ChooserItem
    {
        std::string_view guid, source, class_path;
        int index{}, quantity{};
        bool stackable{};
        KeepPolicy policy{};
    };

    struct ChooserDraft
    {
        std::string_view id, owner;
        int limit{};
        std::span<const ChooserItem> items;
        std::optional<std::span<const std::string_view>> confirmed;
    };

    struct ChooserResult
    {
        bool visible{};
        std::string_view reason;
    };

    struct ChooserSubmission
    {
        std::uint64_t sequence{};
        std::vector<std::string> guids;
    };

    ChooserResult show_chooser(const native_resident_party_view::Target&, const ChooserDraft&);
    std::optional<ChooserSubmission> chooser_submission(const native_resident_party_view::Target&, std::string_view wipe_id);
    bool chooser_result(const native_resident_party_view::Target&, std::string_view wipe_id,
                        std::uint64_t sequence, bool accepted);
    bool clear_chooser(RC::Unreal::UWorld* world = nullptr);
}

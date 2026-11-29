#pragma once

#include "loot_escrow.hpp"

#include <functional>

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

namespace RC::Unreal { class UWorld; class UObject; }
namespace silverfish::native_resident_party_view { struct Target; }

namespace silverfish::inventory_wipe
{
    struct BagRecovery
    {
        std::string_view status;
        int count{};
        bool accepted{};
    };

    // Exact stock rows are appended atomically. The borrowed owner predicate
    // verifies the live visit before mutation and after the stock copy.
    BagRecovery recover_stock_bag(RC::Unreal::UObject* pool, RC::Unreal::UObject* save, int expected_count,
                                  const std::function<bool()>& owner_current);
    BagRecovery apply_stock_bag(std::span<const loot_escrow::StockRow> rows, RC::Unreal::UObject* save,
                                const std::function<bool()>& owner_current);
    std::string_view read_stock_bag_rows(RC::Unreal::UObject* pool, int offset, int count,
                                        std::vector<loot_escrow::StockRow>& rows);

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

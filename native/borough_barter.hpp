#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace RC::LuaMadeSimple { class Lua; }
namespace RC::Unreal { class UObject; }

namespace silverfish::borough_barter
{
    using NpcBarterGuid = std::array<std::uint32_t, 4>;

    struct NpcBarterSelection
    {
        NpcBarterGuid guid;
        int units;
    };

    enum class NpcBarterDirection { to_guest, from_guest };

    struct NpcBarterTransfer
    {
        NpcBarterDirection direction;
        NpcBarterGuid source_guid, transferred_guid;
        std::string item_class;
        int units, source_units, source_ammo;
        // Stock import text for the incoming row or for the outbound partial's original-GUID remainder.
        std::string guest_row;
    };

    struct NpcBarterRequest
    {
        RC::Unreal::UObject *pawn{}, *detached_save{}, *canonical_save{}, *trader{};
        NpcBarterGuid stock_id{};
        std::span<const NpcBarterSelection> give, receive;
        int cash{};
        bool export_transfers{};
        std::optional<NpcBarterGuid> transient_id;
    };

    struct NpcBarterResult
    {
        bool exchanged{};
        std::string_view message;
        std::string receipt;
        int wallet_before{}, wallet_after{};
        std::vector<NpcBarterTransfer> transfers;
    };

    struct NpcBarterCatalogRequest
    {
        RC::Unreal::UObject *pawn{}, *detached_save{}, *canonical_save{}, *trader{};
        std::optional<NpcBarterGuid> transient_id;
    };

    struct NpcBarterOffer
    {
        NpcBarterGuid guid;
        std::string item_class;
        int ammo, value;
        double weight, quote;
        bool never_drop;
        std::string row;
    };

    struct NpcBarterPreference
    {
        std::string item_class;
        double weight;
    };

    struct NpcBarterCatalog
    {
        NpcBarterGuid stock_id{};
        int cash{}, seed{};
        double minimum_weapon_value{};
        bool accepts_cash{};
        std::vector<NpcBarterOffer> items;
        std::vector<NpcBarterPreference> preferences;
    };

    struct NpcBarterCatalogResult
    {
        std::string_view error;
        NpcBarterCatalog catalog;
    };

    std::optional<std::vector<NpcBarterSelection>> parse_npc_barter_selection(std::string_view text);

    // The caller authenticates this NPC identity and supplies a live session token for transient stock.
    NpcBarterCatalogResult read_npc_catalog(const NpcBarterCatalogRequest& request);

    // The caller authenticates the current guest visit and stock window before invoking this on the game thread.
    NpcBarterResult exchange_npc(const NpcBarterRequest& request);
    void register_lua(RC::LuaMadeSimple::Lua& lua);
}

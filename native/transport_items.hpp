#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace RC::LuaMadeSimple
{
    class Lua;
}

namespace RC::Unreal { class UObject; class UWorld; }
namespace silverfish::session_observation { struct Snapshot; struct HostRoster; }

namespace silverfish::native_transport
{
    struct ResidentPersonalUse
    {
        std::uint64_t sequence;
        std::string_view body;
    };

    // Only call on the game thread. The record stays queued until consumed.
    bool resident_consumable_damage(RC::Unreal::UObject* pawn, RC::Unreal::UObject* source);
    std::optional<ResidentPersonalUse> observe_resident_personal_use(const session_observation::Snapshot& snapshot,
        RC::Unreal::UObject* save, RC::Unreal::UObject* inventory_screen);
    bool resident_consumable_waiting();
    void consume_resident_personal_use(std::uint64_t sequence);
    std::uint64_t resident_vitals_use_sequence(std::string_view session, std::string_view visit);
    void retire_resident_personal_use();
    std::optional<ResidentPersonalUse> peek_resident_sealed_use();
    void consume_resident_sealed_use(std::uint64_t sequence);
    bool resident_stash_stable();
    bool resident_backpack_stable();

    struct ResidentInventoryDrop
    {
        std::uint64_t sequence;
        std::string_view body;
    };

    // Both seats capture the stock debit and real actor birth on the game thread.
    // The record stays queued until accepted by the local bridge.
    std::optional<ResidentInventoryDrop> observe_resident_inventory_drop(const session_observation::Snapshot& snapshot,
        RC::Unreal::UObject* save, std::string_view host_scope = {});
    bool resident_inventory_drop_pending();
    void consume_resident_inventory_drop(std::uint64_t sequence);
    void retire_resident_inventory_drops();
    RC::Unreal::UObject* find_resident_dropped_actor(RC::Unreal::UWorld*, RC::Unreal::UObject* pawn,
        std::string_view full_name);
    // Reenable stock interaction only for a final refusal from the current worker.
    bool release_resident_dropped_actor(RC::Unreal::UWorld*, RC::Unreal::UObject* pawn,
        std::string_view full_name);
    bool resident_drop_waiting_for_adoption(RC::Unreal::UObject* actor);

    struct ResidentTransportIntent
    {
        std::uint64_t sequence;
        std::string_view kind;
        std::string guid;
        std::string_view entry;
    };

    struct TransportResult
    {
        bool accepted{};
        std::string_view status;
        std::int32_t quantity{};
        std::string_view payload;
    };

    // The bridge supplies the admitted stock seat. Only the host can commit or emit a trip.
    bool configure_resident_transport(const session_observation::Snapshot&, RC::Unreal::UObject* save,
        std::string_view host_scope = {});
    std::optional<ResidentTransportIntent> peek_resident_transport();
    bool consume_resident_transport(std::uint64_t sequence);
    void retire_resident_transport();
    TransportResult operate_resident_transport(const session_observation::Snapshot&, RC::Unreal::UObject* save,
        std::string_view host_scope, std::string_view kind, std::string_view operation, std::string_view guid,
        std::int32_t quantity = 0, std::string_view payload = {});

    struct MatrixResult
    {
        bool accepted{};
        std::string_view status;
        std::string rows;
    };

    MatrixResult operate_resident_matrix(const session_observation::Snapshot&, const session_observation::HostRoster&,
        RC::Unreal::UObject* save,
        std::string_view host_scope, std::string_view operation, std::string_view guid,
        std::string_view trip, std::string_view payload);
    struct MatrixPose
    {
        std::array<double, 3> position, rotation;
    };
    std::optional<MatrixPose> resident_matrix_departure(const session_observation::Snapshot&, RC::Unreal::UObject* save,
        std::string_view campaign, std::string_view destination, std::string_view guid, std::string_view trip);

    struct ResidentShopMove
    {
        std::string guid;
        bool sell;
        int value, quantity;
    };

    struct ResidentShopUnload
    {
        std::string guid;
        int rounds;
    };

    // These calls belong to one admitted guest's exact top stock shop widget.
    bool enroll_resident_shop(const session_observation::Snapshot& snapshot, RC::Unreal::UObject* save,
        RC::Unreal::UObject* screen, bool ready);
    bool replace_resident_shop_preview(RC::Unreal::UObject* screen, const std::array<RC::Unreal::UObject*, 3>& sources,
        const std::array<RC::Unreal::UObject*, 3>& backups);
    std::optional<ResidentShopMove> take_resident_shop_move(RC::Unreal::UObject* screen);
    std::optional<ResidentShopUnload> take_resident_shop_unload(RC::Unreal::UObject* screen);
    void retire_resident_shop(RC::Unreal::UObject* screen);

    void install_hooks();
    void uninstall_hooks();
    void register_lua(RC::LuaMadeSimple::Lua& lua);
    void clear_scope();
}

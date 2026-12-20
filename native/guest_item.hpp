#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace RC::LuaMadeSimple
{
    class Lua;
}

namespace RC::Unreal
{
    class FStructProperty;
    class UClass;
    class UObject;
    class UWorld;
}

namespace silverfish::borough_barter { struct SewerInventoryChange; }

namespace silverfish::native_guest_item
{
    using ShotVector = std::array<double, 3>;
    struct ShotView
    {
        ShotVector direction{};
        std::optional<ShotVector> eye, target, muzzle;
        std::string contact_actor;
        std::optional<ShotVector> contact;
    };

    struct EquipmentSelection
    {
        std::uint64_t sequence;
        std::string guid;
        RC::Unreal::UObject* receiver;
    };

    // The caller qualifies the local guest seat and keeps its current save
    // alive for this game-thread read. The receiver is borrowed.
    std::optional<EquipmentSelection> observe_local_equipment_selection(RC::Unreal::UObject* pawn,
        const RC::Unreal::UObject* expected_save);

    struct DetachedEquipmentSelection
    {
        bool accepted{};
        std::string_view status, kind;
        int rounds{};
        std::string ammo_class;
        RC::Unreal::UObject* actor{};
    };

    DetachedEquipmentSelection select_detached_equipment(RC::Unreal::UObject* pawn,
        RC::Unreal::UObject* save, std::string_view guid);

    struct ThrowablePose
    {
        ShotVector location, rotation;
    };

    struct ThrowableIntent
    {
        std::uint64_t sequence{};
        std::string guid, item_class;
        int before{}, fuse_ms{-1};
        bool toss{};
        std::optional<ThrowablePose> pose;
    };

    struct DetachedThrowable
    {
        bool accepted{};
        std::string_view status;
        int before{}, after{}, fuse_ms{-1};
        std::string item_class, projectile;
    };

    std::optional<ThrowableIntent> observe_resident_throwable(RC::Unreal::UObject* pawn, RC::Unreal::UObject* save);
    bool resident_throwable_pending();
    void consume_resident_throwable(std::uint64_t sequence);
    void retire_resident_throwables();
    DetachedThrowable throw_detached(RC::Unreal::UObject* pawn, RC::Unreal::UObject* save, std::string_view guid,
        std::string_view item_class, int before, bool toss, int fuse_ms, const std::optional<ThrowablePose>& pose);

    bool still_equipped(RC::Unreal::UObject* pawn, RC::Unreal::UObject* save, RC::Unreal::UObject* actor);

    struct InventoryLayoutDelta
    {
        std::uint64_t sequence{};
        std::string body;
    };

    struct BlowtorchFuel
    {
        std::string guid;
        int rounds{};
        bool stock_value{};
    };

    std::optional<BlowtorchFuel> read_resident_blowtorch_fuel(RC::Unreal::UObject* pawn,
        RC::Unreal::UObject* save, RC::Unreal::UObject* actor);
    bool record_resident_blowtorch_debit(RC::Unreal::UObject* pawn, RC::Unreal::UObject* save,
        const BlowtorchFuel& before, const BlowtorchFuel& after);

    // The ordinary resident bridge calls this on its verified local seat. A
    // report stays pending until the bridge successfully enqueues that sequence.
    std::optional<InventoryLayoutDelta> observe_inventory_layout(RC::Unreal::UObject* pawn,
        RC::Unreal::UObject* save, bool inventory_open);
    void consume_inventory_layout(std::uint64_t sequence);
    void retire_inventory_layout();
    void begin_resident_backpack(RC::Unreal::UObject* pawn, RC::Unreal::UObject* save);
    bool begin_resident_workbench(RC::Unreal::UObject* pawn, RC::Unreal::UObject* save);
    void finish_resident_workbench(RC::Unreal::UObject* pawn, RC::Unreal::UObject* save);
    std::optional<InventoryLayoutDelta> observe_resident_backpack(RC::Unreal::UObject* pawn,
        RC::Unreal::UObject* save, bool (*stable)());
    std::optional<InventoryLayoutDelta> peek_resident_backpack();
    void consume_resident_backpack(std::uint64_t sequence);
    void open_resident_stash(RC::Unreal::UObject* pawn, RC::Unreal::UObject* save, RC::Unreal::UObject* stash);
    void note_resident_stash_save(RC::Unreal::UObject* stash);
    std::optional<InventoryLayoutDelta> observe_resident_stash(RC::Unreal::UObject* pawn,
        RC::Unreal::UObject* save, bool (*stable)());
    void consume_resident_stash(std::uint64_t sequence);
    inline constexpr std::size_t resident_stash_report_limit = 16000;
    // Moves typed host-owned item rows between fixed slots and the backpack.
    std::string_view apply_detached_inventory_layout(RC::Unreal::UObject* pawn,
        RC::Unreal::UObject* save, std::string_view body);
    // Consume one exact stock container and adopt the guest's typed backpack results together.
    // The caller owns the visit and operation receipt.
    std::string_view apply_detached_container_use(RC::Unreal::UObject* pawn,
        RC::Unreal::UObject* save, std::string_view body);

    struct InventoryBootstrapCapture
    {
        std::string body;
        std::string_view reason;
    };
    inline constexpr std::size_t inventory_bootstrap_max_bytes = 36 * 1024 * 1024;

    struct InventoryBootstrapVisit
    {
        std::string_view session, visit, map, scope, pawn;
    };

    // The host caller supplies the authenticated guest pawn and detached save.
    InventoryBootstrapCapture capture_inventory_bootstrap(RC::Unreal::UObject* pawn,
        RC::Unreal::UObject* expected_detached_save);
    // Empty status means the complete private inventory was verified.
    std::string_view apply_inventory_bootstrap(RC::Unreal::UWorld* world,
        const InventoryBootstrapVisit& visit, std::string_view body);
    // Apply one authenticated typed pickup to the exact current stock backpack.
    bool stock_pickup_auto_equip(RC::Unreal::UWorld* world, RC::Unreal::UObject* item);
    void auto_equip_received_pickup(RC::Unreal::UWorld* world, RC::Unreal::UObject* pawn, RC::Unreal::UObject* save,
                                   std::string_view guid, bool report, bool merged);
    std::string_view apply_ordinary_pickup(RC::Unreal::UWorld* world, const InventoryBootstrapVisit& visit,
        std::string_view guid, std::string_view item_class, std::string_view text, std::optional<int> previous = {},
        bool loadout_merge = false, std::string_view world_drop = {});
    // Apply a settled sale to the current private backpack. Empty means applied or already reflected locally.
    std::string_view apply_ordinary_shop_transfer(RC::Unreal::UWorld* world, const InventoryBootstrapVisit& visit,
        std::string_view guid, std::string_view item_class, int quantity, std::optional<int> expected_ammo = {},
        std::string_view remainder = {});
    // Apply the stock barter debits and reward to the local backpack atomically.
    std::string_view apply_ordinary_sewer_exchange(RC::Unreal::UWorld* world, const InventoryBootstrapVisit& visit,
        std::span<const borough_barter::SewerInventoryChange> changes);
    bool inventory_bootstrap_ready(const RC::Unreal::UObject* save);
    // Restore the selected stock item only for an already hydrated local save.
    std::string_view restore_inventory_selection(RC::Unreal::UObject* pawn, RC::Unreal::UObject* save);
    std::string_view refresh_inventory_bootstrap_stats(RC::Unreal::UObject* pawn, RC::Unreal::UObject* save);

    struct LockpickAccounting
    {
        bool accepted{};
        std::string_view status;
        int remaining{-1};
    };

    LockpickAccounting settle_detached_lockpick(RC::Unreal::UObject* pawn,
        RC::Unreal::UObject* save, std::string_view guid, int before, bool spent);

    struct DetachedReload
    {
        bool accepted{};
        std::string_view status, kind;
        int before{-1}, after{-1}, reserve_before{-1}, reserve_after{-1}, primary_rounds{-1};
        std::string ammo_class, primary_ammo_class, transfer;
    };

    // Settle a stock reload against the authenticated detached guest inventory.
    DetachedReload reload_detached(RC::Unreal::UObject* pawn, RC::Unreal::UObject* save,
        std::string_view guid, bool underbarrel, std::string_view requested_round);

    struct DetachedShot
    {
        bool accepted{};
        std::string_view status;
        int before{-1}, after{-1};
        RC::Unreal::UClass* projectile{};
        int projectile_count{};
    };

    inline constexpr int resident_projectile_limit = 32;
    inline constexpr std::size_t resident_contact_body_limit = 768;
    RC::Unreal::UClass* stock_resident_projectile(RC::Unreal::UObject* receiver, int& expected_births,
        bool& direct_contact);
    RC::Unreal::UObject* resident_projectile_mesh(RC::Unreal::UObject* target);
    bool valid_resident_projectile_bone(std::string_view bone);
    int direct_round_id(RC::Unreal::UClass* projectile, int count);
    DetachedShot reported_direct_round(int id, int before, int after);
    DetachedShot debit_detached_shot(RC::Unreal::UObject* pawn, RC::Unreal::UObject* save,
        std::string_view guid, int before, int after);
    std::string_view apply_detached_shot_contact(RC::Unreal::UObject* pawn, RC::Unreal::UObject* save,
        RC::Unreal::UClass* projectile, std::string_view actor, const ShotVector& impact, const ShotVector& velocity,
        std::string_view bone, bool guest_defeat, double guest_loss);

    struct ReloadAmmoDebit
    {
        std::string_view guid;
        std::int32_t before, after;
    };

    struct ReloadAmmoCredit
    {
        std::string_view guid;
        std::int32_t before, after;
        std::string_view row;
    };

    struct ReloadTransfer
    {
        std::string_view guid, ammo_class;
        std::int32_t rounds_before, rounds_after, reserve_before, reserve_after;
        std::span<const ReloadAmmoDebit> stacks;
        std::string_view previous_ammo{};
        std::int32_t previous_rounds{};
        std::span<const ReloadAmmoCredit> returned{};
    };

    // Mirror a guest's already-completed primary reload into its detached host save.
    std::string_view apply_detached_reload(RC::Unreal::UObject* pawn, RC::Unreal::UObject* save,
        const ReloadTransfer& reload);
    inline constexpr std::size_t resident_reload_body_limit = 4096;

    bool begin_local_reload(RC::Unreal::UObject* pawn, RC::Unreal::UObject* save, std::string_view guid,
        RC::Unreal::UClass* selected_ammo = nullptr);
    std::string read_local_reload(RC::Unreal::UObject* pawn, RC::Unreal::UObject* save);
    void clear_local_reload();

    struct ReloadProjection
    {
        std::string_view session, visit, map, scope, pawn, guid, ammo_class;
        std::uint64_t revision;
        std::int32_t rounds_before, rounds_after, reserve_before, reserve_after;
        bool underbarrel;
        std::span<const ReloadAmmoDebit> stacks;
        std::string_view previous_ammo{}, returned_guid{}, returned_row{};
        std::int32_t previous_rounds{};
        std::string_view receipt_key{};
    };

    inline constexpr std::string_view reload_projection_replayed = "guest_reload_projection_already_applied";

    // Apply one authenticated stock reload settlement to the selected guest save.
    std::string_view project_ordinary_reload(RC::Unreal::UWorld* world, const ReloadProjection& projection);
    RC::Unreal::UObject* active_loki_barrel(RC::Unreal::UObject* pawn, RC::Unreal::UObject* receiver);
    // An empty identity is pending for a qualified runtime prop whose reference has not arrived.
    std::optional<std::string> projectile_world_identity(RC::Unreal::UWorld* world, RC::Unreal::UObject* target,
        RC::Unreal::UObject* component, RC::Unreal::UObject* server);
    bool is_authored_destructible_contact(RC::Unreal::UObject* target, RC::Unreal::UWorld* world);
    std::string shared_contact_identity(RC::Unreal::UObject* target);
    bool bind_stock_npc_contact_reference(RC::Unreal::UObject* marker);
    void clear_stock_npc_contact_references();
    RC::Unreal::UObject* shared_npc_target(std::string_view identity, RC::Unreal::UWorld* world);
    RC::Unreal::UObject* shared_npc_reference(std::string_view identity, RC::Unreal::UWorld* world);
    std::string local_equipped_identity(RC::Unreal::UObject* pawn, RC::Unreal::UObject* receiver);
    RC::Unreal::UClass* carried_item_class(RC::Unreal::UObject* save, std::string_view guid);
    ShotView capture_shot_view(RC::Unreal::UObject* pawn, RC::Unreal::UObject* held, RC::Unreal::UObject* barrel = nullptr);
    bool take_ammo_supported(RC::Unreal::UObject* item_class, int rounds);
    struct TakeAmmoResult
    {
        bool accepted{};
        std::string_view status;
        int before{-1}, remaining{-1}, taken{-1}, equipment_index{-1};
        std::string created_guid, ammo_class, weapon_class;
    };

    // Unload the admitted local guest's weapon immediately and return the exact stock ammo identity it created.
    TakeAmmoResult take_ammo_ordinary(RC::Unreal::UWorld* world, const InventoryBootstrapVisit& visit,
        RC::Unreal::UObject* pawn, RC::Unreal::UObject* save, std::string_view source, int expected);
    // The caller has verified an explicit host refusal for this exact local unload receipt.
    std::string_view rollback_take_ammo_ordinary(RC::Unreal::UWorld* world, const InventoryBootstrapVisit& visit,
        std::string_view source_guid, std::string_view weapon_class, int rounds,
        std::string_view ammo_guid, std::string_view ammo_class);
    // Replay the same stock transaction on the authenticated detached save using the local ammo identity.
    TakeAmmoResult take_ammo_detached(RC::Unreal::UObject* pawn, RC::Unreal::UObject* save,
        std::string_view source, std::string_view created_guid, int expected,
        std::string_view expected_weapon = {}, std::string_view expected_ammo = {});
    std::optional<int> quick_drop_ammo(RC::Unreal::UObject* pawn, RC::Unreal::UObject* save,
                                       RC::Unreal::UObject* item_class, int slot, int stored);
    std::string_view finish_local_removal(RC::Unreal::UObject* pawn, RC::Unreal::UObject* save,
                                         RC::Unreal::UObject* prior_actor, int slot, std::string_view identity,
                                         std::optional<int> rounds);
    std::string_view finish_stock_drop_removal(RC::Unreal::UObject* pawn, RC::Unreal::UObject* save,
        RC::Unreal::UObject* prior_actor, bool host, int slot, std::string_view identity);
    bool split_stock_stack(RC::Unreal::UObject* context, RC::Unreal::FStructProperty* row_type, const void* input,
                           int amount, void* portion, void* remainder);
    void register_lua(RC::LuaMadeSimple::Lua& lua);
    void shutdown();
}

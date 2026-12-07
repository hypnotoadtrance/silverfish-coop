#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace RC::LuaMadeSimple
{
    class Lua;
}

namespace RC::Unreal
{
    class UObject;
    class UFunction;
    class UWorld;
}

namespace silverfish::authored_loot
{
    struct Profile;
}

namespace silverfish::native_interaction_input { struct ResidentPress; }
namespace silverfish::session_observation { struct Snapshot; enum class Seat; }

namespace silverfish::shared_loot
{
    inline constexpr std::size_t max_container_slots = 7;
    using ContainerAddresses = std::array<std::uintptr_t, max_container_slots>;
    using ContainerActors = std::array<RC::Unreal::UObject*, max_container_slots>;
    using JunkSlots = std::array<std::string, max_container_slots>;

    struct EscrowOwner
    {
        RC::Unreal::UWorld* world{};
        RC::Unreal::UObject* pawn{};
        RC::Unreal::UObject* save{};
        RC::Unreal::UObject* stock{};
    };
    struct ResidentRoll
    {
        RC::Unreal::UObject* crate{};
        std::string name, error;
        ContainerActors items{};
        std::size_t slots{};
        std::string_view trait;
        int trait_calls{};
        bool invoked{}, looted{};
        std::optional<double> lid_roll;
        bool vehicle{};
        JunkSlots junk;
    };

    bool capturing_resident_vehicle_lid();
    void capture_resident_vehicle_lid(RC::Unreal::UObject* actor, RC::Unreal::UObject* component,
        const std::array<double, 3>& location, const std::array<double, 3>& rotation, float seconds);

    // The isolated fixture requests this for one exact resident press. Spawn
    // time is part of stock time, and an unreached phase retains its zero value.
    struct ResidentOpenPhases
    {
        std::uint64_t sequence{};
        std::int64_t admission_us{}, trait_us{}, qualify_us{}, bind_us{}, stock_us{};
        std::int64_t spawn_us{}, spawn_calls{}, verify_us{};
    };

    const authored_loot::Profile* authored_profile(RC::Unreal::UObject* crate);
    bool is_resident_vehicle(const authored_loot::Profile&);
    bool is_known_resident_crate_press(RC::Unreal::UWorld* world, RC::Unreal::UObject* box, bool host = false);
    std::string resident_crate_press_name(RC::Unreal::UWorld* world, RC::Unreal::UObject* box, bool host = false);
    std::string resident_crate_identity(RC::Unreal::UWorld* world, RC::Unreal::UObject* crate);
    std::size_t resident_crate_capacity(RC::Unreal::UWorld* world, RC::Unreal::UObject* crate,
        std::optional<double> vehicle_roll = {});
    std::optional<double> settled_resident_guest_vehicle_lid(RC::Unreal::UWorld* world, RC::Unreal::UObject* crate);
    RC::Unreal::UObject* find_resident_crate(RC::Unreal::UWorld* world, std::string_view exact_name,
        bool include_vehicle = false);
    enum class CrateReplenishment { unavailable, retained, replenished, expired };
    std::wstring timed_crate_activation_key(RC::Unreal::UWorld* world, RC::Unreal::UObject* crate);
    CrateReplenishment resident_crate_replenishment(
        RC::Unreal::UWorld* world, RC::Unreal::UObject* canonical, std::string_view exact_name);
    CrateReplenishment streamed_crate_roll_status(RC::Unreal::UWorld* world, RC::Unreal::UObject* canonical,
        std::string_view exact_name);
    std::size_t timed_crate_rollover_capacity(RC::Unreal::UWorld* world, RC::Unreal::UObject* canonical,
        std::string_view exact_name, std::optional<double> lid_roll);
    std::string_view activate_timed_crate_rollover(RC::Unreal::UWorld* world, RC::Unreal::UObject* canonical,
        std::string_view exact_name, std::optional<double> lid_roll, const JunkSlots& junk);
    std::size_t detached_crate_capacity(RC::Unreal::UWorld* world, std::string_view exact_name,
        std::optional<double> lid_roll);
    std::size_t retained_detached_crate_capacity(RC::Unreal::UWorld* world, RC::Unreal::UObject* canonical,
        std::string_view exact_name);
    std::string_view remember_detached_crate_roll(RC::Unreal::UWorld* world, RC::Unreal::UObject* canonical,
        std::string_view exact_name, std::optional<double> lid_roll, const JunkSlots& junk);
    std::optional<ResidentRoll> open_resident_crate(RC::Unreal::UWorld* world,
        const native_interaction_input::ResidentPress& press, RC::Unreal::UObject* save,
        ResidentOpenPhases* phases = nullptr);
    std::optional<ResidentRoll> open_resident_host_crate(RC::Unreal::UWorld* world,
        const native_interaction_input::ResidentPress& press, RC::Unreal::UObject* save);
    bool retire_resident_roll(RC::Unreal::UWorld* world, const ResidentRoll& roll);
    std::optional<JunkSlots> parse_resident_junk(std::string_view selection, std::size_t slots, std::size_t typed_rows);
    void queue_resident_junk(RC::Unreal::UWorld* world, RC::Unreal::UObject* driver,
        RC::Unreal::UObject* canonical, RC::Unreal::UObject* crate, std::string_view scope, const JunkSlots& selection);
    void publish_resident_junk(const session_observation::Snapshot& snapshot, std::string_view scope);
    void clear_resident_junk();
    std::string_view adopt_resident_crate(RC::Unreal::UWorld* world, RC::Unreal::UObject* crate,
        RC::Unreal::UObject* pawn, std::optional<double> vehicle_roll = {});
    bool project_resident_crate(RC::Unreal::UWorld* world, RC::Unreal::UObject* pawn, std::string_view name,
        std::optional<double> vehicle_roll = {}, std::string_view occurrence = {});
    void append_resident_host_vehicle_lid(std::string& frame, RC::Unreal::UWorld* world);
    void append_resident_runtime_crates(std::string&, const session_observation::Snapshot&,
        session_observation::Seat, std::string_view visit);
    void clear_resident_runtime_crates(session_observation::Seat);
    const authored_loot::Profile* bind_runtime_crate(RC::Unreal::UObject* crate, RC::Unreal::UWorld* world,
                                                    std::uint16_t id);
    std::size_t profile_index(const authored_loot::Profile& profile);
    const authored_loot::Profile* profile_at(std::size_t index);
    RC::Unreal::UWorld* authored_crate_world(RC::Unreal::UObject* crate, std::string_view* reason = nullptr);
    bool qualified_crate_settings(RC::Unreal::UObject* crate, std::string_view* reason = nullptr);
    bool jiggle_container_lock(RC::Unreal::UObject* crate);
    bool read_spawners(RC::Unreal::UObject* crate, RC::Unreal::UObject* instance, ContainerActors& spawners,
                       std::string_view* reason = nullptr);
    int qualified_container_capacity(std::uintptr_t crate, RC::Unreal::UWorld* world = nullptr);
    bool qualify_escrow_owner(std::uintptr_t pawn, std::uintptr_t save, std::uintptr_t stock, EscrowOwner& owner);
    bool qualify_escrow_owner_in_world(RC::Unreal::UWorld* world, std::uintptr_t pawn, std::uintptr_t save,
                                      std::uintptr_t stock, EscrowOwner& owner);
    bool qualify_stock_drop_capture(RC::Unreal::UWorld* world, std::uintptr_t pawn, std::uintptr_t stock,
                                    EscrowOwner& owner);
    bool verified_escrow_roll(std::uintptr_t crate, const ContainerAddresses& addresses, std::size_t slots,
                              EscrowOwner& owner, ContainerActors& actors, bool consume);
    bool permits_stock_interaction(RC::Unreal::UObject* crate, RC::Unreal::UObject* pawn,
                                   RC::Unreal::UObject* hit, RC::Unreal::UFunction* function);
    bool permits_stock_interaction(RC::Unreal::UObject* crate, RC::Unreal::UFunction* function, const void* args);
    bool permits_stock_script(RC::Unreal::UObject* crate, RC::Unreal::UFunction* function);
    void install_hooks();
    void uninstall_hooks();
    void register_lua(RC::LuaMadeSimple::Lua& lua);
}

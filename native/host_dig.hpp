#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace RC::LuaMadeSimple { class Lua; }
namespace RC::Unreal { class UObject; class UClass; }
namespace silverfish::session_observation { struct Snapshot; }
namespace silverfish::native_host_resume { struct OrdinaryObservation; }

namespace silverfish::native_host_dig
{
    void install_hooks();
    void uninstall_hooks();
    void clear_scope();
    bool stock_spade_class(RC::Unreal::UClass* type);
    enum class GuestContactState { waiting, missed, found };

    struct GuestContact
    {
        std::array<double, 3> point{}, normal{};
        std::string material;
    };

    struct ResidentDig
    {
        std::uint64_t sequence{};
        std::string guid;
        GuestContact contact;
    };

    struct DigResult
    {
        bool accepted{};
        std::string_view status;
    };

    std::optional<ResidentDig> observe_resident_dig(const session_observation::Snapshot&, RC::Unreal::UObject* save);
    void consume_resident_dig(std::uint64_t sequence);
    void retire_resident_dig();
    DigResult apply_resident_dig(RC::Unreal::UObject* pawn, RC::Unreal::UObject* save, std::string_view guid,
        const GuestContact& contact);

    struct HandoffResult
    {
        std::string_view status;
        std::string class_path, text;
    };

    std::string observe_handoff(const native_host_resume::OrdinaryObservation* host);
    HandoffResult command_handoff(const native_host_resume::OrdinaryObservation& host,
        std::span<const std::string_view> fields);

    GuestContactState read_guest_contact(RC::Unreal::UObject* pawn, std::uint64_t sequence, GuestContact& result);
    bool present_guest_input(RC::Unreal::UObject* pawn, RC::Unreal::UObject* spade, std::uint64_t sequence);
    bool manages_buried_source(RC::Unreal::UObject* source);
    void record_buried_product(RC::Unreal::UObject* package);
    void register_lua(RC::LuaMadeSimple::Lua&);
}

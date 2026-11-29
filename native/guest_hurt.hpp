#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <string_view>

namespace RC::Unreal { class UObject; class UWorld; }

namespace silverfish::native_guest_hurt
{
    struct Cue
    {
        std::uint64_t serial{};
        double amount{};
        std::array<double, 3> direction{};
        unsigned mask{};
        bool voice{};
    };

    void install_hooks();
    void uninstall_hooks();
    void queue_passive_damage(RC::Unreal::UWorld* world, RC::Unreal::UObject* pawn, RC::Unreal::UObject* save,
        double damage);
    void append_host(std::string& frame, RC::Unreal::UWorld* world);
    std::string_view play(RC::Unreal::UWorld* world, RC::Unreal::UObject* pawn, RC::Unreal::UObject* save,
        std::string_view session, std::string_view visit, const Cue& cue);
}

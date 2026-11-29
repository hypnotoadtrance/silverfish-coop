#pragma once

#include <string>
#include <string_view>

namespace RC::Unreal { class UClass; class UObject; }
namespace silverfish::session_observation { struct HostRoster; }

namespace RC::LuaMadeSimple { class Lua; }

namespace silverfish::native_lenny_quest
{
    void install_hooks();
    void uninstall_hooks();
    void register_lua(RC::LuaMadeSimple::Lua& lua);

    std::string observe_resident_host(const session_observation::HostRoster& roster,
        RC::Unreal::UObject* canonical, std::string_view campaign);

    // Scoped around an existing verified stock damage call. The evidence
    // expires with its native caller, with no projectile actor spawned.
    class ResidentBallisticContact
    {
    public:
        ResidentBallisticContact(RC::Unreal::UObject* target, RC::Unreal::UObject* pawn,
            RC::Unreal::UClass* projectile);
        ~ResidentBallisticContact();
        ResidentBallisticContact(const ResidentBallisticContact&) = delete;
        ResidentBallisticContact& operator=(const ResidentBallisticContact&) = delete;

        RC::Unreal::UClass* matching_projectile(RC::Unreal::UObject* target, RC::Unreal::UObject* pawn) const;
        static const ResidentBallisticContact* current();

    private:
        RC::Unreal::UObject *target{}, *pawn{};
        RC::Unreal::UClass* projectile{};
        const ResidentBallisticContact* previous{};
    };
}

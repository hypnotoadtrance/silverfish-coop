#pragma once

#include <string>
#include <string_view>

namespace RC::LuaMadeSimple
{
    class Lua;
}

namespace RC::Unreal
{
    class UClass;
    class UObject;
}

namespace silverfish::native_guest_consumable
{
    bool qualifies_personal_consumable(RC::Unreal::UClass* type);
    bool qualifies_resident_personal_consumable(RC::Unreal::UClass* type);
    std::string apply_detached_personal_use(RC::Unreal::UObject* pawn, RC::Unreal::UObject* guest,
        RC::Unreal::UObject* host, std::string_view body);
    bool qualifies_mail_package(RC::Unreal::UClass* type);
    bool qualifies_missing_contact_package(RC::Unreal::UClass* type);
    bool qualifies_stock_container(RC::Unreal::UClass* type);
    void install_hooks();
    void uninstall_hooks();
    void register_lua(RC::LuaMadeSimple::Lua& lua);
}

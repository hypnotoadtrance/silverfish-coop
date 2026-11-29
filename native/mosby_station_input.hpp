#pragma once
#include <string_view>

namespace RC::LuaMadeSimple { class Lua; }
namespace RC::Unreal
{
    class UObject;
    class UFunction;
    class UWorld;
    namespace Hook { template <typename> class TCallbackIterationData; }
}

namespace silverfish::mosby_station_input
{
    std::string_view resident_profile(RC::Unreal::UWorld* world, RC::Unreal::UObject* pawn,
        RC::Unreal::UObject* component, RC::Unreal::UFunction* function = nullptr);
    void route(RC::Unreal::Hook::TCallbackIterationData<void>& call, RC::Unreal::UObject* actor,
        RC::Unreal::UFunction* function, const void* parameters);
    void register_lua(RC::LuaMadeSimple::Lua& lua);
    void clear_scope();
}

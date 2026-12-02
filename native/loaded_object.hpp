#pragma once

#include <Unreal/UObject.hpp>
#include <Unreal/UObjectHashTables.hpp>

namespace silverfish::loaded_objects
{
    // Use a fully qualified path. Missing or unloading objects during travel
    // must never fall back to scanning the global Unreal object array.
    template <typename T>
    T* find(const RC::CharType* path)
    {
        namespace U = RC::Unreal;
        if (!U::FUObjectHashTables::IsAvailable()) return nullptr;

        constexpr auto destroying = static_cast<U::EObjectFlags>(U::RF_BeginDestroyed | U::RF_FinishDestroyed);
        auto* object = U::FUObjectHashTables::StaticFindObjectByPath(nullptr, path, false, true);
        if (!object || object->HasAnyFlags(destroying) || object->IsUnreachable()) return nullptr;
        return U::Cast<T>(object);
    }
}

#pragma once

#include "weather_reflection.hpp"

#include <array>
#include <cstdint>

namespace silverfish::resident_stash
{
    namespace U = RC::Unreal;
    using Guid = std::array<std::uint32_t, 4>;
    inline constexpr auto stash_class = STR("/Game/Classes/Actors/Stash_Master_BP.Stash_Master_BP_C");
    inline constexpr auto stash_type = STR("/Game/Classes/Libraries/Structs/Stash_Struct.Stash_Struct");
    inline constexpr auto guid_type = STR("/Script/CoreUObject.Guid");

    struct Schema
    {
        U::FArrayProperty *stores{}, *contents{};
        U::FStructProperty *entry{}, *id{};
        U::FBoolProperty* combined{};

        bool bind(U::UObject* save, U::FStructProperty* item)
        {
            namespace stock = weather_reflection;
            stores = stock::member<U::FArrayProperty>(save, STR("Stashes"));
            combined = stock::member<U::FBoolProperty>(save, STR("CombineStashes"));
            entry = stores ? U::CastField<U::FStructProperty>(stores->GetInner()) : nullptr;
            auto* type = stock::find<U::UScriptStruct>(stash_type);
            if (!item || !type || !combined || !entry || entry->GetStruct().Get() != type) return false;
            id = stock::field<U::FStructProperty>(type, STR("Stash_ID_6_90081F6E44D7BFA5FA8C15887774759B"));
            contents = stock::field<U::FArrayProperty>(type, STR("Contents_9_134977CA456AB05C7AE11DAAF3F758BE"));
            auto* row = contents ? U::CastField<U::FStructProperty>(contents->GetInner()) : nullptr;
            return id && id->GetSize() == sizeof(Guid) && id->GetStruct().Get() == stock::find<U::UScriptStruct>(guid_type) &&
                row && row->GetStruct().Get() == item->GetStruct().Get() && row->GetSize() == item->GetSize();
        }

        const Guid& identity(const void* stash) const
        {
            return *id->ContainerPtrToValuePtr<Guid>(stash);
        }

        U::FScriptArrayHelper items(const void* stash) const
        {
            return {contents, contents->ContainerPtrToValuePtr<void>(stash)};
        }
    };
}

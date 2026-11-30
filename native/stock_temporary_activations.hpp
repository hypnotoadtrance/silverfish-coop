#pragma once

#include <string_view>

#include <Unreal/CoreUObject/UObject/FStrProperty.hpp>
#include <Unreal/CoreUObject/UObject/UnrealType.hpp>
#include <Unreal/Property/ScriptArrayHelper.hpp>

namespace silverfish::stock_activations
{
    namespace Unreal = RC::Unreal;

    struct TemporaryActivations
    {
        Unreal::FArrayProperty* array{};
        Unreal::FStrProperty* item{};
        static constexpr int max_count = 8192;

        explicit TemporaryActivations(Unreal::FArrayProperty* property)
            : array(property), item(array ? Unreal::CastField<Unreal::FStrProperty>(array->GetInner()) : nullptr) {}

        explicit operator bool() const
        {
            return item && item->GetOffset_Internal() == 0 && item->GetArrayDim() == 1 &&
                item->GetSize() == sizeof(Unreal::FString);
        }

        Unreal::FScriptArrayHelper rows(Unreal::UObject* save) const
        {
            return {array, array->ContainerPtrToValuePtr<void>(save)};
        }

        int find(Unreal::FScriptArrayHelper& rows, std::wstring_view key, int start = 0) const
        {
            for (int index = start; index < rows.Num(); ++index)
            {
                const auto& value = item->GetPropertyValue(rows.GetRawPtr(index));
                if (value.Len() == static_cast<int>(key.size()) && key == *value) return index;
            }
            return -1;
        }
    };
}

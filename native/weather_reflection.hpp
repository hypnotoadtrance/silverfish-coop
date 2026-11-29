#pragma once

#include <Unreal/AActor.hpp>
#include <Unreal/CoreUObject/UObject/Class.hpp>
#include <Unreal/CoreUObject/UObject/UnrealType.hpp>
#include <Unreal/UObjectHashTables.hpp>

#include <array>
#include <cstddef>
#include <cstring>
#include <optional>

namespace silverfish::weather_reflection
{
    namespace U = RC::Unreal;

    template <typename T = U::UObject>
    T* find(const U::TCHAR* path)
    {
        return U::Cast<T>(U::FUObjectHashTables::StaticFindObjectByPath(nullptr, path, false, true));
    }

    inline bool valid(U::UObject* value)
    {
        constexpr auto destroyed = static_cast<U::EObjectFlags>(U::RF_BeginDestroyed | U::RF_FinishDestroyed);
        return value && !value->IsUnreachable() && !value->HasAnyFlags(destroyed);
    }

    inline bool live(U::UObject* value)
    {
        return valid(value) && !value->HasAnyFlags(static_cast<U::EObjectFlags>(U::RF_ClassDefaultObject | U::RF_ArchetypeObject));
    }

    inline bool exact(U::UObject* value, const U::TCHAR* path)
    {
        return live(value) && value->GetClassPrivate() == find<U::UClass>(path);
    }

    template <typename T>
    T* field(U::UStruct* type, const U::TCHAR* name)
    {
        auto* property = type ? U::CastField<T>(type->GetPropertyByNameInChain(name)) : nullptr;
        return property && property->GetArrayDim() == 1 ? property : nullptr;
    }

    template <typename T>
    T* member(U::UObject* object, const U::TCHAR* name)
    {
        return live(object) ? field<T>(object->GetClassPrivate(), name) : nullptr;
    }

    inline U::UObject* object_field(U::UObject* object, const U::TCHAR* name)
    {
        auto* property = member<U::FObjectProperty>(object, name);
        return property ? property->GetObjectPropertyValue(property->ContainerPtrToValuePtr<void>(object)) : nullptr;
    }

    inline std::optional<bool> flag(U::UObject* object, const U::TCHAR* name)
    {
        auto* property = member<U::FBoolProperty>(object, name);
        return property ? std::optional{property->GetPropertyValueInContainer(object)} : std::nullopt;
    }

    inline bool write_flag(U::UObject* object, const U::TCHAR* name, bool value)
    {
        auto* property = member<U::FBoolProperty>(object, name);
        if (!property) return false;
        property->SetPropertyValueInContainer(object, value);
        return property->GetPropertyValueInContainer(object) == value;
    }

    inline bool live_actor(U::UObject* value, U::UWorld* world)
    {
        auto* type = find<U::UClass>(STR("/Script/Engine.Actor"));
        return live(value) && type && value->IsA(type) && flag(value, STR("bActorIsBeingDestroyed")) == false &&
            static_cast<U::AActor*>(value)->GetWorld() == world;
    }

    struct Call
    {
        U::UFunction* target{};
        alignas(16) std::array<std::byte, 0x120> data{};

        Call(U::UObject* receiver, const U::TCHAR* path, int count, std::size_t bytes, bool static_function = false)
        {
            if (!valid(receiver) || receiver->HasAnyFlags(U::RF_ClassDefaultObject) != static_function) return;
            auto* function = find<U::UFunction>(path);
            auto* owner = function ? U::Cast<U::UClass>(function->GetOuterPrivate()) : nullptr;
            if (live(function) && owner && receiver->IsA(owner) && function->HasAnyFunctionFlags(U::FUNC_Native) &&
                !function->HasAnyFunctionFlags(U::FUNC_Net) && function->HasAnyFunctionFlags(U::FUNC_Static) == static_function &&
                function->GetNumParms() == count && function->GetParmsSize() == bytes && bytes <= data.size())
                target = function;
        }

        template <typename T>
        T* param(const U::TCHAR* name, std::size_t offset, std::size_t size, bool result = false) const
        {
            auto* property = field<T>(target, name);
            if (!property || property->GetOffset_Internal() != offset || property->GetSize() != size ||
                !property->HasAnyPropertyFlags(U::CPF_Parm) || property->HasAnyPropertyFlags(U::CPF_ReturnParm) != result ||
                (result && property != target->GetReturnProperty())) return nullptr;
            return property;
        }

        bool object(const U::TCHAR* name, std::size_t offset, const U::TCHAR* expected, bool result = false) const
        {
            auto* property = param<U::FObjectProperty>(name, offset, sizeof(void*), result);
            return property && property->GetPropertyClass().Get() == find<U::UClass>(expected);
        }

        U::FStructProperty* structure(const U::TCHAR* name, std::size_t offset, std::size_t size,
            const U::TCHAR* type) const
        {
            auto* property = param<U::FStructProperty>(name, offset, size);
            return property && property->GetStruct().Get() == find<U::UScriptStruct>(type) ? property : nullptr;
        }

        void invoke(U::UObject* receiver) { receiver->ProcessEvent(target, data.data()); }

        template <typename T>
        void copy_at(std::size_t offset, const T& value)
        {
            std::memcpy(data.data() + offset, &value, sizeof(value));
        }

        U::UObject* output(std::size_t offset) const
        {
            U::UObject* value{};
            std::memcpy(&value, data.data() + offset, sizeof(value));
            return value;
        }

        bool set_bool(const U::TCHAR* field, std::size_t offset, bool value)
        {
            auto* property = param<U::FBoolProperty>(field, offset, 1);
            if (!property) return false;
            property->SetPropertyValueInContainer(data.data(), value);
            return true;
        }
    };

    inline bool invoke_empty(U::UObject* object, const U::TCHAR* function)
    {
        Call call{object, function, 0, 0};
        if (!call.target || call.target->GetReturnProperty()) return false;
        call.invoke(object);
        return true;
    }

    inline std::optional<bool> read_bool(U::UObject* target, const U::TCHAR* path)
    {
        Call call{target, path, 1, 1};
        auto* value = call.param<U::FBoolProperty>(STR("ReturnValue"), 0, 1, true);
        if (!value) return {};
        call.invoke(target);
        return value->GetPropertyValueInContainer(call.data.data());
    }

    inline U::UObject* owner(U::UObject* component)
    {
        if (!live(component)) return nullptr;
        Call call{component, STR("/Script/Engine.ActorComponent:GetOwner"), 1, sizeof(void*)};
        if (!call.object(STR("ReturnValue"), 0, STR("/Script/Engine.Actor"), true)) return nullptr;
        call.invoke(component);
        return call.output(0);
    }

    inline bool set_visible(U::UObject* target, bool value)
    {
        Call call{target, STR("/Script/Engine.SceneComponent:SetVisibility"), 2, 2};
        if (!call.set_bool(STR("bNewVisibility"), 0, value) || !call.set_bool(STR("bPropagateToChildren"), 1, false)) return false;
        call.invoke(target);
        return true;
    }

    inline bool set_float(U::UObject* target, const U::TCHAR* path, const U::TCHAR* parameter, double value)
    {
        Call call{target, path, 1, sizeof(float)};
        if (!call.param<U::FFloatProperty>(parameter, 0, sizeof(float))) return false;
        call.copy_at(0, static_cast<float>(value));
        call.invoke(target);
        return true;
    }
}

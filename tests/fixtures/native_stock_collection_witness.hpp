#pragma once

#include "../../native/weather_reflection.hpp"

#include <Unreal/FWeakObjectPtr.hpp>

#include <cstdint>

namespace silverfish::fixture::stock_collection_witness
{
    namespace U = RC::Unreal;
    namespace reflection = silverfish::weather_reflection;
    inline constexpr auto stock_save_class = STR("/Game/Classes/Global/SaveGame_BP.SaveGame_BP_C");

    enum class SentinelResult { ready, schema, invalid_object };

    inline SentinelResult make_sentinel(U::FWeakObjectPtr& witness)
    {
        auto* factory = reflection::find(STR("/Script/Engine.Default__GameplayStatics"));
        auto* type = reflection::find<U::UClass>(stock_save_class);
        reflection::Call create{factory, STR("/Script/Engine.GameplayStatics:CreateSaveGameObject"), 2, 16, true};
        auto* kind = create.param<U::FClassProperty>(STR("SaveGameClass"), 0, sizeof(void*));
        if (!type || !kind ||
            kind->GetMetaClass().Get() != reflection::find<U::UClass>(STR("/Script/Engine.SaveGame")) ||
            !create.object(STR("ReturnValue"), sizeof(void*), STR("/Script/Engine.SaveGame"), true))
            return SentinelResult::schema;
        create.copy_at(0, type);
        create.invoke(factory);
        auto* sentinel = create.output(sizeof(void*));
        if (!reflection::live(sentinel) || sentinel->GetClassPrivate() != type || sentinel->IsRootSet())
            return SentinelResult::invalid_object;
        witness = sentinel;
        return witness.Get() == sentinel ? SentinelResult::ready : SentinelResult::invalid_object;
    }

    struct QualifiedCollection
    {
        U::UObject* system = reflection::find(STR("/Script/Engine.Default__KismetSystemLibrary"));
        reflection::Call call{system, STR("/Script/Engine.KismetSystemLibrary:CollectGarbage"), 0, 0, true};

        explicit operator bool() const { return call.target && !call.target->GetReturnProperty(); }
        void request() { call.invoke(system); }
    };

    struct FrameWitness
    {
        U::FWeakObjectPtr sentinel;
        std::int64_t last_live_us{}, first_stale_us{};

        void observe(std::int64_t mark_us)
        {
            if (mark_us <= 0 || first_stale_us) return;
            if (sentinel.IsStale(false, false)) first_stale_us = mark_us;
            else last_live_us = mark_us;
        }
    };
}

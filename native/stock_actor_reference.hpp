#pragma once

namespace RC::Unreal { class AActor; class UObject; class UWorld; }

namespace silverfish::native_stock_actor_reference
{
    // A stock TargetPoint replicates the exact referenced actor through Owner.
    RC::Unreal::AActor* spawn(RC::Unreal::UWorld*, RC::Unreal::AActor* owner, double encoded_height);
    bool publish(RC::Unreal::AActor* marker);
}

#include <Unreal/UAssetRegistry.hpp>
#include <Unreal/UAssetRegistryHelpers.hpp>

// Crossroads can stream without the worker squad in memory. Resolve the
// stock recipe before invoking the same spawner used by ambient groups.
static RC::Unreal::UObject* fixture_squad(const RC::Unreal::TCHAR* name)
{
    auto* recipe = find<U::UObject>(name);
    if (recipe) return recipe;
    auto* object = U::UAssetRegistryHelpers::GetAssetRegistry().ObjectPointer;
    if (!object || object->GetClassPrivate() != find<U::UClass>(STR("/Script/AssetRegistry.AssetRegistryImpl")))
        return nullptr;
    auto asset = static_cast<U::UAssetRegistry*>(object)->GetAssetByObjectPath(U::FName{name, U::FNAME_Add});
    if (asset.PackageName().IsNone()) return nullptr;
    U::UAssetRegistryHelpers::GetAsset(asset);
    return find<U::UObject>(name);
}

// Appended to campaign_npc.cpp only in the isolated Crossroads fixture.
// Run a stock squad recipe at an unused authored marker. Leave the director,
// normal random population and both peers' replication paths untouched.
bool crossroads_spawn(RC::Unreal::UWorld* world, bool boar)
{
    if (!world || world->GetPathName() != world_path || network(world, true).seat != Seat::Host) return false;
    auto* recipe = fixture_squad(boar ? boar_squads[0] :
        STR("/Game/Classes/Libraries/DataAssets/Squads/Freelancers/Freelance_Stalker.Freelance_Stalker"));
    if (!exact(recipe, data_class)) return false;
    auto* function = find<U::UFunction>(spawn_path);
    SpawnSchema schema;
    if (!schema.bind_base(function).empty()) return false;
    auto* patrol = field<U::FArrayProperty>(function, STR("PatrolPoints"));
    auto* inner = patrol ? U::CastField<U::FObjectProperty>(patrol->GetInner()) : nullptr;
    alignas(16) std::array<std::byte, 32> arguments{};
    if (!inner || inner->GetPropertyClass().Get() != find<U::UClass>(STR("/Script/Engine.Actor")) ||
        patrol->GetOffset_Internal() != sizeof(void*) || !patrol->HasAnyPropertyFlags(U::CPF_Parm) ||
        patrol->GetOffset_Internal() + patrol->GetSize() > schema.count->GetOffset_Internal() ||
        function->GetParmsSize() > arguments.size()) return false;
    for (auto number : crossroads.markers)
    {
        const auto path = std::wstring{crossroads.marker_prefix} + std::to_wstring(number);
        auto* marker = find<U::AActor>(path.c_str());
        auto* leader = marker ? leader_property(marker) : nullptr;
        if (!placed_spawner(marker, world) || byte_field(marker, STR("Role")) != 3 ||
            !leader || live(get_object(leader, marker))) continue;
        schema.data->SetObjectPropertyValue(schema.data->ContainerPtrToValuePtr<void>(arguments.data()), recipe);
        patrol->InitializeValue_InContainer(arguments.data());
        marker->ProcessEvent(function, arguments.data());
        patrol->DestroyValue_InContainer(arguments.data());
        return schema.count->GetPropertyValue(schema.count->ContainerPtrToValuePtr<void>(arguments.data())) > 0;
    }
    return false;
}

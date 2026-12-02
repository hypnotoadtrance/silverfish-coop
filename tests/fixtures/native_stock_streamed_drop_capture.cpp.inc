// Append to stock_enemy_drops.cpp in an isolated fixture build.
namespace silverfish::stock_enemy_drops
{
    bool seed_streamed_drop_proof(U::UWorld* world, U::UObject* source, U::UObject* reward)
    {
        if (!available() || !listen_instance(world) || !native_host_resume::ordinary_active() ||
            !authority_in_level(static_cast<U::AActor*>(source), world) || !item_in_world(reward, world) ||
            reward->HasAnyFlags(U::RF_WasLoaded) || already_observed(world, reward)) return false;
        auto* actor = static_cast<U::AActor*>(reward);
        if (actor->GetLevel() == object(world, STR("PersistentLevel")) ||
            actor->GetLevel() != static_cast<U::AActor*>(source)->GetLevel() || !begin_roll(world)) return false;
        record_drop(reward, RC::to_utf8_string(source->GetFullName()), {}, false, OrdinaryOrigin::buried);
        return true;
    }
}

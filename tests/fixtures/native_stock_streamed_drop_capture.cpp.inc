// Append to stock_enemy_drops.cpp in an isolated fixture build.
namespace silverfish::native_guest_drop_projection
{
    bool stage_retired_stock_slot_proof();
}

namespace silverfish::stock_enemy_drops
{
    bool seed_streamed_drop_proof(U::UWorld* world, U::UObject* source, U::UObject* reward)
    {
        if (!available() || !listen_instance(world) || !native_host_resume::ordinary_active() ||
            !authority_in_level(static_cast<U::AActor*>(source), world) || !item_in_world(reward, world) ||
            reward->HasAnyFlags(U::RF_WasLoaded) || already_observed(world, reward)) return false;
        auto* actor = static_cast<U::AActor*>(reward);
        if (actor->GetLevel() == object(world, STR("PersistentLevel")) ||
            actor->GetLevel() != static_cast<U::AActor*>(source)->GetLevel() || !begin_roll(world) ||
            !native_guest_drop_projection::stage_retired_stock_slot_proof()) return false;
        auto* instance = listen_instance(world);
        auto* pawn = object(instance, STR("As Player FP"));
        auto* save = object(instance, STR("SaveSlot_Ref"));
        auto* level = actor->GetLevel();
        auto* visibility = field<U::FBoolProperty>(level, STR("bIsVisible"));
        if (!live(pawn) || !live(save) || ordinary.world.Get() != world ||
            ordinary.pawn.Get() != pawn || ordinary.save.Get() != save || ordinary.pending ||
            (farmhouse.candidate && !farmhouse.adopted) ||
            std::ranges::any_of(recent, [](const auto& row) { return row.ordinary.has_value(); }) ||
            !visibility || !visibility->GetPropertyValueInContainer(level)) return false;
        record_drop(reward, RC::to_utf8_string(source->GetFullName()), {}, false, OrdinaryOrigin::buried);

        // Sample the native queue during the hidden phase of the same loaded
        // room. Restore its visibility before the engine takes another tick.
        visibility->SetPropertyValueInContainer(level, false);
        const bool hidden = native_zone::loaded_actor_level(actor, world) &&
            !native_zone::visible_actor_level(actor, world);
        const auto premature = hidden ? observe_ordinary_drop(world, pawn, save) : std::nullopt;
        visibility->SetPropertyValueInContainer(level, true);
        return hidden && !premature && std::ranges::any_of(recent, [reward](const auto& row) {
            return row.actor.Get() == reward && row.ordinary == OrdinaryOrigin::buried;
        });
    }
}

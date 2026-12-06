// Append to stock_prop_motion.cpp in the isolated stock inventory drop proof.
namespace silverfish::stock_drop_fixture
{
    unsigned publish(U::UWorld* world, U::AActor* actor)
    {
        const auto scope = native_save_scope::selected_id();
        if (!native_stock_prop_motion::can_publish_adopted_loot(world, scope) || !authority(actor) ||
            actor->GetWorld() != world || actor->HasAnyFlags(U::RF_WasLoaded) ||
            flag(actor, STR("Physics")) != true) return 0;
        auto* box = object_field(actor, STR("Box"));
        if (!exact(box, STR("/Script/Engine.BoxComponent")) || engine::owner(box) != actor ||
            object_field(actor, STR("RootComponent")) != box || !publish_rigid_motion(actor)) return 0;
        return publish_reference(world, actor);
    }

    U::AActor* resolve(U::UWorld* world, unsigned reference)
    {
        if (!U::IsInGameThreadRaw() || !live(world) || !reference || reference > reference_limit) return nullptr;
        auto* driver = object_field(world, STR("NetDriver"));
        auto* connection = object_field(driver, STR("ServerConnection"));
        auto [id, actor] = native_stock_prop_motion::find_guest_runtime(world, connection, nullptr, reference);
        return id == reference && live(actor) && !actor->HasAnyFlags(U::RF_WasLoaded) &&
            native_zone::visible_actor_level(actor, world) ? actor : nullptr;
    }
}

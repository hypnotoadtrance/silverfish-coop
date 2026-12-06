// Append to stock_prop_motion.cpp in the isolated stock inventory drop proof.
namespace silverfish::stock_drop_fixture
{
    unsigned publish(U::UWorld* world, U::AActor* actor)
    {
        return native_stock_prop_motion::publish_stock_drop_body(world, actor, native_save_scope::selected_id());
    }

    U::AActor* resolve(U::UWorld* world, unsigned reference)
    {
        auto* driver = object_field(world, STR("NetDriver"));
        auto* connection = object_field(driver, STR("ServerConnection"));
        return connection ? native_stock_prop_motion::resolve_guest_stock_drop_body(world, connection, reference)
            : native_stock_prop_motion::resolve_stock_drop_body(world, native_save_scope::selected_id(), reference);
    }
}

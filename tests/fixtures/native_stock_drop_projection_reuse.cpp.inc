// Append to guest_drop_projection.cpp in the isolated streamed drop build.
namespace silverfish::native_guest_drop_projection
{
    bool stage_retired_stock_slot_proof()
    {
        if (!ready()) return false;
        auto slots = std::span{projections}.subspan(1);
        const auto slot = std::ranges::find_if(slots, [](const Projection& entry) {
            return !mutable_actor(entry.actor.object.Get());
        });
        if (slot == slots.end() || !slot->lease.id.empty()) return false;
        // A deferred destruction can leave the original-binding bits behind after the weak actor expires.
        slot->actor.stock_original = true;
        slot->actor.enemy_original = true;
        return true;
    }
}

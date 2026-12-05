// Appended only to the private campaign NPC translation unit.
namespace silverfish::campaign_npc
{
    U::AActor* restored_flayer_fixture(U::UWorld* world, std::string& source)
    {
        if (!U::IsInGameThreadRaw() || !env("SILVERFISH_COOP_HEADLESS") ||
            !env("SILVERFISH_COOP_NATIVE_STOCK_FLAYER_PROOF") || !world || scope.world.Get() != world || scope.seat != Seat::Host)
            return nullptr;
        const auto& squad = scope.flayers.latest;
        auto* spawner = squad.spawner.Get();
        if (squad.stage != "stock_antfarm" || scope.flayers.receipts == 0 || squad.replicated <= 0 ||
            !placed_spawner(spawner, world)) return nullptr;
        for (const auto& handle : squad.cohort)
        {
            auto* actor = U::Cast<U::AActor>(handle.Get());
            if (!stock_npc_for_combat(actor, world, NpcFamily::Flayer) || !bool_field(actor, STR("Alive"), true)) continue;
            source = RC::to_utf8_string(spawner->GetPathName());
            return actor;
        }
        return nullptr;
    }
}

#ifdef SILVERFISH_PRIVATE_STOCK_FLAYER_DELAY
namespace
{
    U::FWeakObjectPtr released_flayer_health_world;

    bool delay_fixture_flayer_health(U::UObject* npc)
    {
        return env("SILVERFISH_COOP_HEADLESS") && env("SILVERFISH_COOP_NATIVE_STOCK_FLAYER_PROOF") &&
            npc_family(npc) == NpcFamily::Flayer && released_flayer_health_world.Get() != identities.world.Get();
    }
}

namespace silverfish::campaign_npc
{
    bool release_fixture_flayer_health(U::UWorld* world, std::string_view key)
    {
        auto* npc = resolve_resident_npc(world, key);
        if (!npc || identities.seat != Seat::Host || !delay_fixture_flayer_health(npc)) return false;
        released_flayer_health_world = world;
        return true;
    }

    bool waiting_for_fixture_flayer_health(U::UWorld* world, unsigned number)
    {
        if (!number || !identity_current(world) || identities.seat != Seat::Client) return false;
        return std::ranges::any_of(identities.pending, [&](const IdentityCandidate& candidate)
        {
            auto* marker = U::Cast<U::AActor>(candidate.actor.Get());
            if (!identity_marker(marker) || marker_number(marker) != number || live_marker_health(marker) ||
                candidate.due <= Clock::now()) return false;
            auto* npc = object(marker, STR("Owner"));
            auto* health = field<U::FDoubleProperty>(npc, STR("Health"));
            return exact_runtime_npc(npc, world, Seat::Client) && npc_family(npc) == NpcFamily::Flayer &&
                bool_field(npc, STR("Alive"), true) && health && health->GetPropertyValueInContainer(npc) == 0. &&
                !identities.actors.contains(npc);
        });
    }
}
#endif

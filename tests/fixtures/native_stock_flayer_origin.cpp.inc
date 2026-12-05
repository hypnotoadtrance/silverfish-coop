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

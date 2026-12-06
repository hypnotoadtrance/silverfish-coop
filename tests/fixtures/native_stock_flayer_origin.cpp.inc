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

    U::AActor* fresh_flayer_fixture(U::UWorld* world, std::string& source, std::string& status)
    {
        static U::FWeakObjectPtr visit, actor, marker;
        static std::string outcome;
        status = "stock_flayer_fixture_waiting_cohort";
        if (!U::IsInGameThreadRaw() || !env("SILVERFISH_COOP_HEADLESS") ||
            !env("SILVERFISH_COOP_NATIVE_STOCK_FLAYER_PROOF") || !world) return nullptr;
        const auto active = network(world, false, true);
        if (active.seat != Seat::Host || active.director != &crossroads || !identity_current(world)) return nullptr;
        if (visit.Get() != world)
        {
            visit = world;
            actor.Reset();
            marker.Reset();
            outcome.clear();
        }

        if (outcome.empty())
        {
            // Wait for the cooked recipe and the authored map marker to be loaded by Antfarm.
            // A different stock marker starts a new squad after the guest has joined.
            std::string original;
            if (!restored_flayer_fixture(world, original)) return nullptr;
            auto* recipe = scope.flayers.latest.data.Get();
            auto* previous = U::Cast<U::AActor>(scope.flayers.latest.spawner.Get());
            if (!previous || !exact(recipe, data_class) || recipe->GetPathName() != flayer_squad) return nullptr;
            auto* director = find<U::UObject>(crossroads.director);
            auto* host = exact_director(director, active) ? U::Cast<U::AActor>(local_pawn(director, active)) : nullptr;
            if (!host || !one_remote_pawn(active)) return nullptr;
            const auto point = host->K2_GetActorLocation();

            U::AActor* spawner{};
            double nearest = 35000.;
            for (auto number : crossroads.markers)
            {
                const auto path = std::wstring{crossroads.marker_prefix} + std::to_wstring(number);
                auto* candidate = find<U::AActor>(path.c_str());
                auto* leader = candidate ? leader_property(candidate) : nullptr;
                if (!placed_spawner(candidate, world) || candidate == previous || byte_field(candidate, STR("Role")) != 3 ||
                    !leader || live(get_object(leader, candidate))) continue;
                const auto at = candidate->K2_GetActorLocation();
                const auto distance = std::hypot(point.X() - at.X(), point.Y() - at.Y(), point.Z() - at.Z());
                if (distance >= 500. && distance < nearest)
                {
                    nearest = distance;
                    spawner = candidate;
                }
            }
            if (!spawner) return nullptr;

            auto* function = find<U::UFunction>(spawn_path);
            SpawnSchema schema;
            if (auto failure = schema.bind_base(function); !failure.empty())
            {
                status = failure;
                outcome = status;
                return nullptr;
            }
            auto* patrol = field<U::FArrayProperty>(function, STR("PatrolPoints"));
            auto* point_type = patrol ? U::CastField<U::FObjectProperty>(patrol->GetInner()) : nullptr;
            std::size_t parameters{};
            for (auto* parameter : U::TFieldRange<U::FProperty>(function, U::EFieldIterationFlags::None))
                if (parameter->HasAnyPropertyFlags(U::CPF_Parm)) ++parameters;
            alignas(16) std::array<std::byte, 32> arguments{};
            if (!point_type || point_type->GetPropertyClass().Get() != find<U::UClass>(STR("/Script/Engine.Actor")) ||
                parameters != 3 || patrol->GetOffset_Internal() != sizeof(void*) ||
                patrol->GetOffset_Internal() + patrol->GetSize() > schema.count->GetOffset_Internal() ||
                !patrol->HasAnyPropertyFlags(U::CPF_Parm) || function->GetParmsSize() > arguments.size())
            {
                outcome = "stock_flayer_fixture_spawn_parameters_unverified";
                status = outcome;
                return nullptr;
            }

            Actors original_actors;
            if (!scene_npcs(world, flayer_class, original_actors)) return nullptr;
            Handles baseline;
            for (auto* previous_actor : original_actors) baseline.emplace_back(previous_actor);
            schema.data->SetObjectPropertyValue(schema.data->ContainerPtrToValuePtr<void>(arguments.data()), recipe);
            patrol->InitializeValue_InContainer(arguments.data());
            spawner->ProcessEvent(function, arguments.data());
            const auto spawned = schema.count->GetPropertyValue(schema.count->ContainerPtrToValuePtr<void>(arguments.data()));
            patrol->DestroyValue_InContainer(arguments.data());

            outcome = std::format("stock_flayer_fixture_spawn_count_{}", spawned);
            status = outcome;
            if (spawned < 1 || spawned > max_flayers) return nullptr;
            auto* leader = U::Cast<U::AActor>(object(spawner, STR("SquadLeader_ref")));
            if (!leader || contains(baseline, leader) || !exact(leader, flayer_class) || !in_level(leader, world))
            {
                outcome = "stock_flayer_fixture_no_new_stock_leader";
                status = outcome;
                return nullptr;
            }
            actor = leader;
            marker = spawner;
        }
        auto* leader = U::Cast<U::AActor>(actor.Get());
        auto* spawner = marker.Get();
        if (!leader || !placed_spawner(spawner, world))
        {
            status = outcome;
            return nullptr;
        }
        if (!stock_npc_for_combat(leader, world, NpcFamily::Flayer))
        {
            status = "stock_flayer_fixture_waiting_new_stock_controller";
            return nullptr;
        }
        source = RC::to_utf8_string(spawner->GetPathName());
        return leader;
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

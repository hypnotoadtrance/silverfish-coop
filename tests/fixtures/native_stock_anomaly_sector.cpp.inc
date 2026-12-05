    constexpr std::array anomaly_sector_classes{
        STR("/Game/Classes/Anomalies/AnglerLamp_BP.AnglerLamp_BP_C"),
        STR("/Game/Classes/Anomalies/Observers_BP.Observers_BP_C"),
        STR("/Game/Classes/Anomalies/Pyrogeist_BP.Pyrogeist_BP_C"),
    };
    std::array<U::FWeakObjectPtr, anomaly_sector_classes.size()> anomaly_sector_actors;

    std::string stock_anomaly_sector(const Seat& seat, std::string_view verb, Role role)
    {
        auto* world = U::Cast<U::UWorld>(seat.world.Get());
        auto* pawn = U::Cast<U::AActor>(seat.pawn.Get());
        const bool host = role == Role::host;
        if (!stock_actor(pawn, world, host ? 3 : 2) ||
            session::world_package(world) != "/Game/Classes/Maps/Maps_OverWorld/Observitory_P")
            return "anomaly_sector_wrong_world";
        const auto kind = verb.back();
        if (kind < '0' || kind >= '0' + anomaly_sector_classes.size()) return "anomaly_sector_unknown_type";
        const std::size_t index = kind - '0';
        auto& known = anomaly_sector_actors[index];
        auto* type = load_simmi_script_class(anomaly_sector_classes[index]);
        if (!type) return "anomaly_sector_class_unavailable";
        if (host && verb.starts_with("sector-clear-"))
        {
            if (auto* actor = U::Cast<U::AActor>(known.Get()); stock_actor(actor, world, 3)) actor->K2_DestroyActor();
            known.Reset();
            return "anomaly-sector-cleared";
        }
        std::vector<U::AActor*> actors;
        U::UGameplayStatics::GetAllActorsOfClass(world, type, actors);
        if (!host && verb.starts_with("sector-read-"))
        {
            auto* replica = U::Cast<U::AActor>(known.Get());
            if (!replica)
                for (auto* actor : actors)
                    if (stock_actor(actor, world, 1) && actor->GetClassPrivate() == type)
                    {
                        if (replica) return "anomaly_sector_ambiguous_replica";
                        replica = actor;
                    }
            if (!replica) return "anomaly_sector_waiting_replica";
            if (replica->GetActorEnableCollision() || replica->IsActorTickEnabled())
                return "anomaly_sector_waiting_replica";
            known = replica;
            return "anomaly-sector-passive";
        }
        if (host && verb.starts_with("sector-publish-"))
        {
            auto* actor = U::Cast<U::AActor>(known.Get());
            auto* replicates = stock_actor(actor, world, 3) ? field<U::FBoolProperty>(actor, STR("bReplicates")) : nullptr;
            return replicates && replicates->GetPropertyValueInContainer(actor) ? "anomaly-sector-published" : "anomaly_sector_waiting_publication";
        }
        if (!verb.starts_with("sector-spawn-")) return "anomaly_sector_unknown_action";
        auto* field_type = load_simmi_script_class(STR("/Game/Classes/Actors/AnomalyField_BP.AnomalyField_BP_C"));
        const auto origin = pawn->K2_GetActorLocation();
        auto* spawner = stock_weather_spawn(world, pawn, field_type, U::FVector{origin.X() + 440., origin.Y(), origin.Z() + 70.},
            1, [](U::AActor*) { return true; });
        if (!spawner) return "anomaly_sector_spawn_field_unavailable";
        auto* choices = field<U::FArrayProperty>(spawner, STR("Anomalies"));
        auto* kind_entry = choices ? U::CastField<U::FClassProperty>(choices->GetInner()) : nullptr;
        auto* min_count = field<U::FIntProperty>(spawner, STR("Min_Spawn"));
        auto* max_count = field<U::FIntProperty>(spawner, STR("Max_Spawn"));
        auto* spawn = spawner->GetFunctionByNameInChain(U::FName{STR("SpawnField"), U::FNAME_Find});
        if (!kind_entry || !min_count || !max_count || !spawn || spawn->GetNumParms() || spawn->GetReturnProperty())
        {
            spawner->K2_DestroyActor();
            return "anomaly_sector_schema_unavailable";
        }
        U::FScriptArrayHelper roster(choices, choices->ContainerPtrToValuePtr<void>(spawner));
        roster.EmptyValues();
        kind_entry->SetObjectPropertyValue(roster.GetRawPtr(roster.AddValue()), type);
        min_count->SetPropertyValueInContainer(spawner, 1);
        max_count->SetPropertyValueInContainer(spawner, 1);
        if (auto* radius = field<U::FFloatProperty>(spawner, STR("SpawnRadius"))) radius->SetPropertyValueInContainer(spawner, 5.f);
        if (auto* radius = field<U::FDoubleProperty>(spawner, STR("SpawnRadius"))) radius->SetPropertyValueInContainer(spawner, 5.);
        spawner->ProcessEvent(spawn, nullptr);
        spawner->K2_DestroyActor();
        std::vector<U::AActor*> after;
        U::UGameplayStatics::GetAllActorsOfClass(world, type, after);
        int created{};
        for (auto* actor : after)
            if (stock_actor(actor, world, 3) && std::ranges::find(actors, actor) == actors.end())
            {
                ++created;
                if (!host) actor->K2_DestroyActor();
                else
                {
                    known = actor;
                    if (auto* relevant = field<U::FBoolProperty>(actor, STR("bAlwaysRelevant")))
                        relevant->SetPropertyValueInContainer(actor, true);
                }
            }
        return std::format("anomaly-sector-spawn\t{}", created);
    }

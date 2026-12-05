    U::FWeakObjectPtr lingering_fixture_child, lingering_fixture_replica;

    bool stock_lingering_fixture_enabled()
    {
        return zone_fixture_enabled() && enabled(L"SILVERFISH_COOP_NATIVE_STOCK_LINGERING_PROOF");
    }

    std::string stock_lingering_fixture(const Seat& seat, std::string_view verb, Role role)
    {
        constexpr auto spawner = STR("/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P.CrossRoads_P:PersistentLevel.Artifact_Spawner_BP_C_29");
        constexpr auto child_type = STR("/Game/Classes/Anomalies/Lingering_Teleport_BP1.Lingering_Teleport_BP1_C");
        auto* world = U::Cast<U::UWorld>(seat.world.Get());
        auto* pawn = U::Cast<U::AActor>(seat.pawn.Get());
        const bool host = role == Role::host;
        if (!stock_actor(pawn, world, host ? 3 : 2) ||
            session::world_package(world) != "/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P")
            return "lingering_fixture_wrong_world";
        if (!host && verb == "lingering-reset")
        {
            lingering_fixture_replica.Reset();
            return "stock-lingering-reset";
        }
        if (host && verb == "lingering-clear")
        {
            if (auto* child = U::Cast<U::AActor>(lingering_fixture_child.Get()); stock_actor(child, world, 3))
                child->K2_DestroyActor();
            lingering_fixture_child.Reset();
            return "stock-lingering-cleared";
        }
        auto* source = find<U::AActor>(spawner);
        if (!live(source) || source->GetWorld() != world || !source->HasAnyFlags(U::RF_WasLoaded))
            return "lingering_fixture_spawner_unavailable";
        auto* type = load_simmi_script_class(child_type);
        if (!type) return "lingering_fixture_class_unavailable";
        std::vector<U::AActor*> actors;
        U::UGameplayStatics::GetAllActorsOfClass(world, type, actors);

        if (verb == "lingering-stock" || verb == "lingering-named")
        {
            auto* pool = field<U::FStructProperty>(source, STR("Pool"));
            auto* handle = pool ? pool->GetStruct().Get() : nullptr;
            auto* name = field<U::FNameProperty>(handle, STR("RowName"));
            auto* center = field<U::FBoolProperty>(source, STR("Center_Amomally"));
            auto* physics = field<U::FBoolProperty>(source, STR("UsePhysics"));
            const U::FName travel{STR("Travel"), U::FNAME_Find};
            auto* method = source->GetFunctionByNameInChain(U::FName{STR("SpawnAnomalies"), U::FNAME_Find});
            if (!pool || !name || !center || !physics || !method || method->GetNumParms() ||
                method->GetReturnProperty()) return "lingering_fixture_spawner_schema";
            auto* entry = pool->ContainerPtrToValuePtr<void>(source);
            auto* original = find<U::UDataTable>(STR("/Game/Classes/Libraries/DataTables/Artifact_SpawnPools_DT.Artifact_SpawnPools_DT"));
            const auto original_name = name->GetPropertyValueInContainer(entry);
            auto* schema = original ? original->GetRowStruct().Get() : nullptr;
            const auto* row = original && !travel.IsNone() ? original->FindRowUnchecked(travel) : nullptr;
            auto* row_physics = field<U::FBoolProperty>(schema, STR("Physics_19_29CCB91A4D3754C5B94C4C9BC97DE14B"));
            if (!row || !row_physics || original_name != travel) return "lingering_fixture_stock_row_unavailable";
            const bool named = verb == "lingering-named";
            const bool expected_physics = !named;
            const U::FName alternate{STR("SFCoopTravel"), U::FNAME_Add};
            if (named)
            {
                if (original->FindRowUnchecked(alternate)) return "lingering_fixture_named_row_exists";
                original->AddRow(alternate, row, schema);
                auto* authored = original->FindRowUnchecked(alternate);
                if (!authored) return "lingering_fixture_named_row_unavailable";
                row_physics->SetPropertyValueInContainer(authored, false);
                name->SetPropertyValueInContainer(entry, alternate);
            }
            const bool original_center = center->GetPropertyValueInContainer(source);
            const bool original_physics = physics->GetPropertyValueInContainer(source);
            center->SetPropertyValueInContainer(source, true);
            physics->SetPropertyValueInContainer(source, !expected_physics);
            source->ProcessEvent(method, nullptr);
            const bool matched_physics = physics->GetPropertyValueInContainer(source) == expected_physics;
            physics->SetPropertyValueInContainer(source, original_physics);
            center->SetPropertyValueInContainer(source, original_center);
            name->SetPropertyValueInContainer(entry, original_name);
            if (named) original->RemoveRow(alternate);
            std::vector<U::AActor*> after;
            U::UGameplayStatics::GetAllActorsOfClass(world, type, after);
            int created{};
            for (auto* child : after)
            {
                if (!stock_actor(child, world, 3) || std::ranges::find(actors, child) != actors.end()) continue;
                ++created;
                if (host)
                {
                    lingering_fixture_child = child;
                    if (auto* relevant = field<U::FBoolProperty>(child, STR("bAlwaysRelevant")))
                        relevant->SetPropertyValueInContainer(child, true);
                    // Pin the stock child so the two samples can identify the same actor.
                    child->SetActorTickEnabled(false);
                }
                else child->K2_DestroyActor();
            }
            return std::format("stock-lingering-spawn\t{}\t{}", created, matched_physics);
        }

        if (host && verb.starts_with("lingering-stage-"))
        {
            auto* child = U::Cast<U::AActor>(lingering_fixture_child.Get());
            if (!stock_actor(child, world, 3) || !bool_field(child, STR("bReplicates"), true) ||
                !bool_field(child, STR("bReplicateMovement"), true)) return "lingering_fixture_waiting_publication";
            const auto base = source->K2_GetActorLocation();
            const auto delta = verb == "lingering-stage-second" ? 1100. : 400.;
            const std::array point{base.X() + delta, base.Y(), base.Z() + 140.};
            if (!silverfish::native_actor_pose::set_location_rotation(child, point, {0., 0., 0.}))
                return "lingering_fixture_set_pose";
            silverfish::weather_reflection::invoke_empty(child, STR("/Script/Engine.Actor:ForceNetUpdate"));
            return std::format("{:.3f},{:.3f},{:.3f}", point[0], point[1], point[2]);
        }
        if (!host && verb.starts_with("lingering-read|"))
        {
            const auto point = melee_player_point(verb.substr(std::string_view{"lingering-read|"}.size()));
            if (!point) return "lingering_fixture_bad_position";
            for (auto* child : actors)
            {
                if (!stock_actor(child, world, 1) || (lingering_fixture_replica.Get() && lingering_fixture_replica.Get() != child))
                    continue;
                const auto at = child->K2_GetActorLocation();
                if (std::hypot(at.X() - (*point)[0], at.Y() - (*point)[1], at.Z() - (*point)[2]) > 35.) continue;
                lingering_fixture_replica = child;
                return std::format("stock-lingering-replica\t{}\t{}\t{}", RC::to_utf8_string(child->GetPathName()),
                    child->GetActorEnableCollision(), child->IsActorTickEnabled());
            }
            return "lingering_fixture_waiting_replica";
        }
        return "lingering_fixture_unhandled";
    }

    constexpr std::array anomaly_sector_classes{
        STR("/Game/Classes/Anomalies/AnglerLamp_BP.AnglerLamp_BP_C"),
        STR("/Game/Classes/Anomalies/Observers_BP.Observers_BP_C"),
        STR("/Game/Classes/Anomalies/Pyrogeist_BP.Pyrogeist_BP_C"),
    };
    std::array<U::FWeakObjectPtr, anomaly_sector_classes.size()> anomaly_sector_actors;

    struct AnomalyFixturePose
    {
        U::FWeakObjectPtr pawn;
        U::FVector origin;
        U::FRotator facing;
    };
    std::optional<AnomalyFixturePose> pyro_contact;

    std::string stock_pyro_contact(const Seat& seat, U::UWorld* world, U::AActor* local,
                                   std::string_view verb, bool host)
    {
        namespace damage = silverfish::fixture::stock_damage;
        auto* body = U::Cast<U::AActor>(anomaly_sector_actors[2].Get());
        if (verb == "pyro-restore" && host)
        {
            if (!pyro_contact) return "pyro-restored";
            const auto prior = std::exchange(pyro_contact, std::nullopt);
            return stock_fixture_restore_guest_pose(seat, U::Cast<U::AActor>(prior->pawn.Get()), prior->origin, prior->facing)
                ? "pyro-restored" : "pyro_restore_unverified";
        }
        if (!stock_actor(body, world, host ? 3 : 1)) return "pyro_body_unavailable";
        if (verb == "pyro-jet")
        {
            auto* sphere = object_field(body, STR("Sphere"));
            auto* type = find<U::UClass>(STR("/Game/Classes/Anomalies/Fire_Jet_Directed_BP.Fire_Jet_Directed_BP_C"));
            if (!type || !live(sphere) || sphere->GetOuterPrivate() != body) return "pyro-jet-waiting";
            std::vector<U::AActor*> jets;
            U::UGameplayStatics::GetAllActorsOfClass(world, type, jets);
            for (auto* jet : jets)
            {
                if (!stock_actor(jet, world, host ? 3 : 1) || jet->GetClassPrivate() != type ||
                    object_field(jet, STR("Instigator")) != body ||
                    object_field(object_field(jet, STR("RootComponent")), STR("AttachParent")) != sphere) continue;
                auto* particles = object_field(jet, STR("NI_FireMassive"));
                auto* asset = object_field(particles, STR("Asset"));
                if (!live(particles) || particles->GetOuterPrivate() != jet ||
                    !live(asset) || asset->GetPathName() != STR("/Game/Assets/PFX/NI_FireJet_Continuous_2.NI_FireJet_Continuous_2"))
                    continue;
                if (party_calls::read_bool(particles, STR("/Script/Engine.ActorComponent:IsActive")) == true &&
                    (host ? jet->GetActorEnableCollision() : !jet->GetActorEnableCollision() && !jet->IsActorTickEnabled()))
                    return "pyro-jet-active";
            }
            return "pyro-jet-waiting";
        }
        if (verb == "pyro-watch" && !host)
            return damage::start(local) ? "pyro-watching" : "pyro_watch_unavailable";
        if (verb == "pyro-vitals")
        {
            auto* target = host && pyro_contact ? pyro_contact->pawn.Get() : local;
            auto* actor = damage::find_seat(target);
            auto* observer = damage::find_seat(local);
            const auto health = actor ? actor->current_health() : std::nullopt;
            const auto local_health = observer ? observer->current_health() : std::nullopt;
            if (!health || !local_health) return "pyro_health_unavailable";
            return std::format("pyro-vitals\t{:.4f}\t{:.4f}\t{}\t{}",
                *health, *local_health, RC::to_utf8_string(body->GetPathName()), damage::describe(*actor));
        }
        if (verb != "pyro-enter" || !host || pyro_contact) return "pyro_unknown_action";
        const auto roster = session::observe_host_roster(world, session::world_package(world), seat.controller.Get(), local, 1);
        if (!roster.roster || roster.roster->guests.size() != 1 ||
            roster.roster->guests.front().state != session::RosterMemberState::ready) return "pyro_guest_unavailable";
        auto* guest = roster.roster->guests.front().pawn;
        if (!stock_actor(guest, world, 3) || !damage::start(local, guest)) return "pyro_watch_unavailable";
        const auto at = body->K2_GetActorLocation();
        const auto here = local->K2_GetActorLocation();
        const auto away = std::atan2(at.Y() - here.Y(), at.X() - here.X());
        const auto facing = guest->K2_GetActorRotation();
        const auto origin = guest->K2_GetActorLocation();
        const auto* watched = damage::find_seat(guest);
        const auto* spectator = damage::find_seat(local);
        const auto initial = watched->current_health();
        const auto host_health = spectator->current_health();
        CrateFixtureFloor floor;
        if (!initial || !host_health || !floor.qualified()) return "pyro_setup_unavailable";
        for (double turn : {0., 1.571, -1.571, 3.142})
        {
            const auto x = at.X() + 420. * std::cos(away + turn), y = at.Y() + 420. * std::sin(away + turn);
            const auto ground = floor.ground(guest, local, body, x, y, at.Z() + 350., at.Z() - 350.);
            if (!ground || !guest->K2_TeleportTo(U::FVector{x, y, *ground + 94.}, facing)) continue;
            pyro_contact = AnomalyFixturePose{guest, origin, facing};
            if (!stock_fixture_publish_guest_pose(seat, guest)) return "pyro_guest_pose_unverified";
            return std::format("pyro-entered\t{:.4f}\t{:.4f}", *initial, *host_health);
        }
        return "pyro_no_clear_contact_lane";
    }

    U::FWeakObjectPtr observer_offering_item;
    std::optional<AnomalyFixturePose> observer_pickup_pose;
    std::optional<AnomalyFixturePose> observer_thrower_pose;
    std::optional<GuestPropGrip> observer_throw_view;

    bool aim_observer_fixture(U::AActor* pawn, U::UObject* controller, U::UObject* camera,
                              const U::FVector& target, melee_fixture::StockCameraPose& before)
    {
        const auto eye = zone_fixture_vector(camera, host_prop_location);
        if (!eye) return false;
        const auto dx = target.X() - (*eye)[0], dy = target.Y() - (*eye)[1], dz = target.Z() - (*eye)[2];
        constexpr double degrees = 180. / std::numbers::pi;
        const FixtureVector angles{std::atan2(dz, std::hypot(dx, dy)) * degrees, std::atan2(dy, dx) * degrees, 0.};
        return stock_melee_control(controller, angles) &&
            melee_fixture::apply_stock_camera_pose(camera, controller, melee_fixture::StockCameraPose{angles, {}}, before);
    }

    std::string stock_observer_offering(const Seat& seat, U::UWorld* world, U::AActor* local,
                                        std::string_view verb, Role role)
    {
        const bool host = role == Role::host;
        auto* observer = U::Cast<U::AActor>(anomaly_sector_actors[1].Get());
        if (!stock_actor(observer, world, host ? 3 : 1)) return "observer_fixture_body_unavailable";
        auto* offering = U::Cast<U::AActor>(observer_offering_item.Get());
        const auto delimiter = verb.find('|');
        const auto action = verb.substr(0, delimiter);
        const auto argument = delimiter == verb.npos ? std::string_view{} : verb.substr(delimiter + 1);
        const bool from_inventory = host && action == "observer-stage-inventory";
        const bool from_throw = verb == "observer-stage-throw";
        if (host && (verb == "observer-stage" || from_throw || from_inventory))
        {
            constexpr auto path = STR("/Game/Classes/Items/Item_Jewely.Item_Jewely_C");
            auto* type = load_simmi_script_class(path);
            auto* guest = stock_merchant_remote(seat, {});
            if (!type || !stock_actor(guest, world, 3) || offering) return "observer_fixture_stage_unavailable";
            // Use a real ground lane so the stock reward can be reached on foot.
            CrateFixtureFloor floor;
            if (!floor.qualified()) return "observer_fixture_ground_unavailable";
            const auto center = local->K2_GetActorLocation();
            std::optional<FixtureVector> lane;
            for (const auto& offset : {FixtureVector{-460., 0., 0.}, FixtureVector{0., 460., 0.},
                                      FixtureVector{0., -460., 0.}, FixtureVector{460., 0., 0.}})
            {
                const auto x = center.X() + offset[0], y = center.Y() + offset[1];
                const auto ground = floor.ground(local, local, observer, x, y, center.Z() + 150., center.Z() - 260.);
                if (!ground) continue;
                const auto step = floor.ground(local, local, observer, x, y + 110., *ground + 90., *ground - 90.);
                const auto source = floor.ground(local, local, observer, x + 265., y, *ground + 90., *ground - 90.);
                if (step && source && std::abs(*step - *ground) < 45. && std::abs(*source - *ground) < 45.)
                {
                    lane = FixtureVector{x, y, *ground + 90.};
                    break;
                }
            }
            if (!lane || !silverfish::native_actor_pose::set_location_rotation(observer, *lane, {0., 0., 0.}))
                return "observer_fixture_ground_unavailable";
            const auto at = observer->K2_GetActorLocation();
            if (from_inventory)
            {
                auto* item = stock_drop_actor(world, argument);
                if (!item || !silverfish::native_guest_drop_projection::owns_actor(item) ||
                    silverfish::native_transport::find_resident_dropped_actor(world, local, argument) != item)
                    return "observer_fixture_inventory_original_unqualified";
                auto* value = field<U::FIntProperty>(item, STR("Value"));
                const FixtureVector source{at.X() + 265., at.Y(), at.Z()};
                const auto ground = floor.ground(local, local, observer, source[0] + 120., source[1],
                                                 source[2] + 30., source[2] - 215.);
                const auto origin = local->K2_GetActorLocation();
                const auto facing = local->K2_GetActorRotation();
                if (!value || !ground || !local->K2_TeleportTo(U::FVector{source[0] + 120., source[1], *ground + 94.}, facing))
                    return "observer_fixture_inventory_lane_unavailable";
                observer_thrower_pose = AnomalyFixturePose{local, origin, facing};
                if (!silverfish::native_actor_pose::set_location_rotation(item, source, {0., 0., 0.}))
                    return "observer_fixture_inventory_lane_unverified";
                value->SetPropertyValueInContainer(item, 2500);
                observer_offering_item = item;
                return "observer-inventory-throw-staged";
            }
            if (from_throw)
            {
                namespace motion = silverfish::native_stock_prop_motion;
                auto* base = load_simmi_script_class(STR("/Game/Classes/Items/Item_Master_BP.Item_Master_BP_C"));
                if (!base) return "observer_fixture_stock_item_class_unavailable";
                std::vector<U::AActor*> candidates;
                U::UGameplayStatics::GetAllActorsOfClass(world, base, candidates);
                for (auto* candidate : candidates)
                {
                    if (!motion::authored_item_body(world, candidate, true) || !candidate->GetActorEnableCollision() ||
                        !bool_field(candidate, STR("bHidden"), false) ||
                        object_field(local, STR("HeldObject")) == candidate || object_field(guest, STR("HeldObject")) == candidate)
                        continue;
                    auto* value = field<U::FIntProperty>(candidate, STR("Value"));
                    if (!value) continue;
                    using silverfish::weather_reflection::Call;
                    Call replicate{candidate, STR("/Script/Engine.Actor:SetReplicates"), 1, 1};
                    Call movement{candidate, STR("/Script/Engine.Actor:SetReplicateMovement"), 1, 1};
                    if (!replicate.set_bool(STR("bInReplicates"), 0, true) ||
                        !movement.set_bool(STR("bInReplicateMovement"), 0, true))
                        return "observer_fixture_offering_replication_unavailable";
                    const FixtureVector source{at.X() + 265., at.Y(), at.Z()};
                    const auto old_guest = guest->K2_GetActorLocation();
                    const auto facing = guest->K2_GetActorRotation();
                    const auto ground = floor.ground(local, local, observer, source[0] + 120., source[1],
                                                     source[2] + 30., source[2] - 215.);
                    if (!ground || !guest->K2_TeleportTo(U::FVector{source[0] + 120., source[1], *ground + 94.}, facing))
                        continue;
                    observer_thrower_pose = AnomalyFixturePose{guest, old_guest, facing};
                    if (!silverfish::native_actor_pose::set_location_rotation(candidate, source, {0., 0., 0.}) ||
                        !stock_fixture_publish_guest_pose(seat, guest)) return "observer_fixture_throw_lane_unverified";
                    value->SetPropertyValueInContainer(candidate, 2500);
                    replicate.invoke(candidate);
                    movement.invoke(candidate);
                    melee_calls::invoke_empty(candidate, STR("/Script/Engine.Actor:ForceNetUpdate"));
                    observer_offering_item = candidate;
                    const auto staged = guest->K2_GetActorLocation();
                    return std::format("observer-throw-staged\t{}\t{:.3f}\t{:.3f}\t{:.3f}\t{:.3f},{:.3f},{:.3f}",
                        RC::to_utf8_string(candidate->GetFullName()), staged.X(), staged.Y(), staged.Z(), at.X(), at.Y(), at.Z());
                }
                return "observer_fixture_authored_physics_item_unavailable";
            }
            auto* item = stock_weather_spawn(world, local, type, U::FVector{at.X() + 265., at.Y(), at.Z()},
                1, [&](U::AActor* actor) {
                    auto* value = field<U::FIntProperty>(actor, STR("Value"));
                    auto* instigator = field<U::FObjectProperty>(actor, STR("Instigator"));
                    if (!value || !instigator || !instigator->GetPropertyClass().Get() || !guest->IsA(instigator->GetPropertyClass().Get())) return false;
                    value->SetPropertyValueInContainer(actor, 2500);
                    instigator->SetObjectPropertyValue(instigator->ContainerPtrToValuePtr<void>(actor), guest);
                    return true;
                });
            if (!stock_actor(item, world, 3)) return "observer_fixture_item_spawn_unavailable";
            observer_offering_item = item;
            return "observer-offering-staged";
        }
        if (host && verb == "observer-impact")
        {
            if (!stock_actor(offering, world, 3)) return "observer_fixture_offering_unavailable";
            auto* value = field<U::FIntProperty>(offering, STR("Value"));
            if (!value) return "observer_fixture_offering_value_unavailable";
            value->SetPropertyValueInContainer(offering, 2500);
            const auto at = observer->K2_GetActorLocation();
            return silverfish::native_actor_pose::set_location_rotation(offering, {at.X(), at.Y(), at.Z()}, {0., 0., 0.})
                ? "observer-offering-contact" : "observer_fixture_contact_unverified";
        }
        if (host && verb == "observer-consumed")
            return stock_actor(offering, world, 3) ? "observer-offering-present" : "observer-offering-consumed";
        if (host && verb == "observer-reset-thrower")
        {
            const auto prior = std::exchange(observer_thrower_pose, std::nullopt);
            if (prior && prior->pawn.Get() == local)
                return local->K2_TeleportTo(prior->origin, prior->facing)
                    ? "observer-thrower-restored" : "observer_fixture_thrower_restore_failed";
            return !prior || stock_fixture_restore_guest_pose(seat, U::Cast<U::AActor>(prior->pawn.Get()), prior->origin, prior->facing)
                ? "observer-thrower-restored" : "observer_fixture_thrower_restore_failed";
        }
        if (!host && verb == "observer-throw-target")
        {
            const auto at = observer->K2_GetActorLocation();
            return std::format("{:.3f},{:.3f},{:.3f}", at.X(), at.Y(), at.Z());
        }

        const bool local_offering = host && observer_thrower_pose && observer_thrower_pose->pawn.Get() == local;
        if ((!host || local_offering) && action == "observer-throw-view-restore")
        {
            const auto prior = std::exchange(observer_throw_view, std::nullopt);
            return !prior || stock_guest_prop_restore_view(local, seat.controller.Get(), prior->camera.Get(), *prior)
                ? "observer-throw-view-restored" : "observer_fixture_throw_view_restore_failed";
        }
        if ((!host || local_offering) && action == "observer-grab")
        {
            auto* item = stock_drop_actor(world, argument);
            auto* body = local_offering && item == offering ? object_field(item, STR("Box"))
                : silverfish::native_stock_prop_motion::authored_item_body(world, item, false);
            if (!body) return "observer-fixture-waiting-offering";
            auto* controller = seat.controller.Get();
            auto* camera = object_field(local, STR("Camera"));
            const auto control = stock_melee_control_rotation(controller);
            const auto at = item->K2_GetActorLocation();
            const auto feet = local->K2_GetActorLocation();
            if (std::hypot(at.X() - feet.X(), at.Y() - feet.Y(), at.Z() - feet.Z()) > 210.)
                return "observer-fixture-waiting-offering";
            if (!control || !live(camera) || observer_throw_view || object_field(local, STR("HeldObject")))
                return "observer_fixture_grab_not_ready";
            GuestPropGrip view{world, local, item, object_field(local, STR("PhysicsHandle")), camera,
                *control, {}, local->K2_GetActorRotation()};
            if (!aim_observer_fixture(local, controller, camera, at, view.before)) return "observer_fixture_grab_aim_failed";
            observer_throw_view = view;
            const bool visible = stock_melee_focus(local, item);
            auto* focused = field<U::FObjectProperty>(local, STR("ActorBeingLookedAt"));
            auto* component = field<U::FObjectProperty>(local, STR("InteractionTarget_Component"));
            auto* distance = field<U::FDoubleProperty>(local, STR("ActorLookedAt_Distance"));
            auto* range = field<U::FDoubleProperty>(local, STR("InteractionRange"));
            const auto eye = zone_fixture_vector(camera, host_prop_location);
            if (!focused || !component || !distance || !range || !eye)
                return "observer_fixture_grab_focus_schema";
            const auto reach = range->GetPropertyValueInContainer(local);
            const auto separation = std::hypot(at.X() - (*eye)[0], at.Y() - (*eye)[1], at.Z() - (*eye)[2]);
            if (!std::isfinite(reach) || !std::isfinite(separation) || separation <= 1. || separation >= reach)
                return "observer_fixture_grab_out_of_reach";
            const U::FWeakObjectPtr previous_target{object_field(local, STR("ActorBeingLookedAt"))};
            const U::FWeakObjectPtr previous_component{object_field(local, STR("InteractionTarget_Component"))};
            const auto previous_distance = distance->GetPropertyValueInContainer(local);
            const auto put = [local](U::FObjectProperty* property, U::UObject* value) {
                property->SetObjectPropertyValue(property->ContainerPtrToValuePtr<void>(local), value);
            };
            if (!visible)
            {
                put(focused, item);
                put(component, body);
                distance->SetPropertyValueInContainer(local, separation);
            }
            const bool grabbed = stock_host_prop_grab(local, false, false) && object_field(local, STR("HeldObject")) == item;
            if (!visible)
            {
                put(focused, previous_target.Get());
                put(component, previous_component.Get());
                distance->SetPropertyValueInContainer(local, previous_distance);
            }
            if (!grabbed)
                return "observer_fixture_grab_unverified";
            return "observer-grab-dispatched";
        }
        if ((!host || local_offering) && action == "observer-throw")
        {
            auto* item = stock_drop_actor(world, argument);
            if (!item || !observer_throw_view || observer_throw_view->actor.Get() != item ||
                object_field(local, STR("HeldObject")) != item) return "observer_fixture_not_holding_offering";
            melee_fixture::StockCameraPose prior;
            if (!aim_observer_fixture(local, seat.controller.Get(), observer_throw_view->camera.Get(),
                                      observer->K2_GetActorLocation(), prior)) return "observer_fixture_throw_aim_failed";
            return stock_host_prop_grab(local, false, false, true) && !object_field(local, STR("HeldObject"))
                ? "observer-throw-dispatched" : "observer_fixture_throw_unverified";
        }
        if (!host && action == "observer-inventory")
            return quick_slot_fixture_run(seat, ZoneFixtureRequest{{}, std::string{argument}, 133, 0}, role);
        if (!host && action == "observer-restore")
        {
            if (!observer_pickup_pose) return "observer-pickup-restored";
            const auto prior = std::exchange(observer_pickup_pose, std::nullopt);
            return prior->pawn.Get() == local && local->K2_TeleportTo(prior->origin, prior->facing)
                ? "observer-pickup-restored" : "observer_fixture_pose_unverified";
        }
        auto* reward = stock_drop_actor(world, argument);
        if (!reward || !reward->GetActorEnableCollision() || !bool_field(reward, STR("bHidden"), false))
            return "observer-reward-absent";
        if (action == "observer-read") return "observer-reward-visible";
        if (host || action != "observer-pickup" || !silverfish::native_guest_drop_projection::owns_actor(reward))
            return "observer_fixture_action_unavailable";
        auto* box = object_field(reward, STR("Box"));
        const auto point = zone_fixture_vector(box, STR("/Script/Engine.SceneComponent:K2_GetComponentLocation"));
        if (!point || box->GetOuterPrivate() != reward) return "observer_fixture_reward_box_unavailable";
        if (!observer_pickup_pose)
            observer_pickup_pose = AnomalyFixturePose{local, local->K2_GetActorLocation(), local->K2_GetActorRotation()};
        std::size_t lane{};
        std::string result = "no_floor_lane";
        for (unsigned attempt = 0; attempt != 8; ++attempt)
        {
            if (!stock_merchant_approach(seat, local, reward, *point, attempt != 0, lane)) break;
            result = stock_pickup_press(seat, reward, box, "SILVERFISH_COOP_NATIVE_STOCK_ANOMALY_MAP_PROOF");
            if (result == "stock_interact_pressed") return result;
        }
        return std::format("observer_fixture_pickup_unverified\t{}\t{:.2f},{:.2f},{:.2f}", result,
            (*point)[0], (*point)[1], (*point)[2]);
    }

    std::string stock_anomaly_sector(const Seat& seat, std::string_view verb, Role role)
    {
        auto* world = U::Cast<U::UWorld>(seat.world.Get());
        auto* pawn = U::Cast<U::AActor>(seat.pawn.Get());
        const bool host = role == Role::host;
        if (!stock_actor(pawn, world, host ? 3 : 2) ||
            session::world_package(world) != "/Game/Classes/Maps/Maps_OverWorld/Observitory_P")
            return "anomaly_sector_wrong_world";
        if (verb.starts_with("pyro-")) return stock_pyro_contact(seat, world, pawn, verb, host);
        if (verb.starts_with("observer-")) return stock_observer_offering(seat, world, pawn, verb, role);
        if (verb.empty()) return "anomaly_sector_unknown_type";
        const auto kind = verb.back();
        if (kind < '0' || kind >= '0' + anomaly_sector_classes.size()) return "anomaly_sector_unknown_type";
        const std::size_t index = kind - '0';
        auto& known = anomaly_sector_actors[index];
        auto* type = load_simmi_script_class(anomaly_sector_classes[index]);
        if (!type) return "anomaly_sector_class_unavailable";
        if (host && verb.starts_with("sector-clear-"))
        {
            if (auto* actor = U::Cast<U::AActor>(known.Get()); stock_actor(actor, world, 3)) actor->K2_DestroyActor();
            if (index == 1)
            {
                if (auto* item = U::Cast<U::AActor>(observer_offering_item.Get()); stock_actor(item, world, 3))
                    item->K2_DestroyActor();
                observer_offering_item.Reset();
            }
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
        const double distance = index == 2 ? 1050. : 440.;
        auto* spawner = stock_weather_spawn(world, pawn, field_type, U::FVector{origin.X() + distance, origin.Y(), origin.Z() + 70.},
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

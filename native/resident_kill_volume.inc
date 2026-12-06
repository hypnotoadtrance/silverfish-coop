namespace
{
    namespace stock = silverfish::weather_reflection;
    namespace death = silverfish::native_death;
    namespace party = silverfish::native_resident_party_view;
    using Point = std::array<double, 3>;
    using namespace std::chrono_literals;
    constexpr auto crossroads = "/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P";
    constexpr auto start_path = STR("/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P.CrossRoads_P:PersistentLevel.PlayerStart_2");
    constexpr auto movement_class = STR("/Script/Engine.CharacterMovementComponent");
    constexpr auto save_class = STR("/Game/Classes/Global/SaveGame_BP.SaveGame_BP_C");
    constexpr auto instance_class = STR("/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C");

    struct SafeGround
    {
        Unreal::FWeakObjectPtr pawn, save;
        Clock::time_point sampled{};
        Point at{};
    };

    struct Rescue
    {
        Unreal::FWeakObjectPtr pawn, save;
        std::int64_t sequence{};
        std::string_view method;
        Point at{};
        bool health_zero{};
        std::string volume;
    };

    struct Resident
    {
        Unreal::FWeakObjectPtr world, driver, canonical, volume;
        std::uint64_t party_visit{};
        bool armed{};
        Clock::time_point next_sample{}, warning_until{};
        const char* warning{};
        std::array<SafeGround, 5> ground;
        std::array<Rescue, 5> recovered;
    };

    thread_local Resident resident;

    struct Geometry
    {
        Unreal::AActor* volume{};
        Unreal::UObject* box{};
        Point center{}, extent{};
        bool crossroads{};
    };

    struct Member
    {
        Unreal::AActor* pawn{};
        Unreal::UObject *save{}, *movement{};
        Point at{};
        double radius{}, height{};
        bool grounded{}, downed{};
    };

    bool finite(const Point& at)
    {
        return std::ranges::all_of(at, [](double axis) { return std::isfinite(axis) && std::abs(axis) < 1e8; });
    }

    double square(double v) { return v * v; }

    double distance_squared(const Point& a, const Point& b)
    {
        return square(a[0]-b[0]) + square(a[1]-b[1]) + square(a[2]-b[2]);
    }

    Point position(Unreal::AActor* actor)
    {
        const auto at = actor->K2_GetActorLocation();
        return {at.X(), at.Y(), at.Z()};
    }

    std::optional<double> capsule_size(Unreal::UObject* capsule, const Unreal::TCHAR* method)
    {
        stock::Call call{capsule, method, 1, sizeof(float)};
        auto* result = call.param<Unreal::FFloatProperty>(STR("ReturnValue"), 0, sizeof(float), true);
        if (!result) return {};
        call.invoke(capsule);
        return result->GetPropertyValueInContainer(call.data.data());
    }

    std::optional<Geometry> volume_geometry(Unreal::UWorld* world, Unreal::UObject* volume)
    {
        auto* level = volume_level(volume, world);
        auto* base = level ? stock::find<Unreal::UClass>(volume_class) : nullptr;
        const bool persistent = level && level == object(world, STR("PersistentLevel"));
        if (!base || !volume->IsA(base) || !authority(volume) ||
            (!persistent && stock::flag(level, STR("bIsVisible")) != true)) return {};
        auto* box = object(volume, STR("Box"));
        if (!exact(box, box_class) || box->GetOuterPrivate() != volume || stock::owner(box) != volume) return {};
        auto* library = stock::find(STR("/Script/Engine.Default__KismetSystemLibrary"));
        stock::Call bounds{library, STR("/Script/Engine.KismetSystemLibrary:GetComponentBounds"), 4, 60, true};
        constexpr auto vector = STR("/Script/CoreUObject.Vector");
        if (!bounds.object(STR("Component"), 0, STR("/Script/Engine.SceneComponent")) ||
            !bounds.structure(STR("Origin"), 8, sizeof(Point), vector) ||
            !bounds.structure(STR("BoxExtent"), 32, sizeof(Point), vector) ||
            !bounds.param<Unreal::FFloatProperty>(STR("SphereRadius"), 56, sizeof(float))) return {};
        bounds.copy_at(0, box);
        bounds.invoke(library);
        Geometry result{static_cast<Unreal::AActor*>(volume), box};
        std::memcpy(result.center.data(), bounds.data.data() + 8, sizeof(Point));
        std::memcpy(result.extent.data(), bounds.data.data() + 32, sizeof(Point));
        if (!finite(result.center) || !finite(result.extent) ||
            !std::ranges::all_of(result.extent, [](double axis) { return axis > 0.; })) return {};
        result.crossroads = persistent && volume->GetPathName() == volume_path;
        if (result.crossroads && (std::abs(result.center[2] + 22574.027039) > 1. ||
            result.extent[2] > 1000. || std::min(result.extent[0], result.extent[1]) < 1000.)) return {};
        return result;
    }

    std::vector<Geometry> active_volumes(Unreal::UWorld* world)
    {
        auto* base = stock::find<Unreal::UClass>(volume_class);
        if (!base) return {};
        std::vector<Unreal::AActor*> actors;
        Unreal::UGameplayStatics::GetAllActorsOfClass(world, base, actors);
        std::vector<Geometry> result;
        for (auto* actor : actors)
        {
            if (!live(actor) || !actor->GetActorEnableCollision()) continue;
            auto* box = object(actor, STR("Box"));
            if (!exact(box, box_class) || box->GetOuterPrivate() != actor ||
                stock::flag(box, STR("bGenerateOverlapEvents")) == false) continue;
            stock::Call collision{box, STR("/Script/Engine.PrimitiveComponent:GetCollisionEnabled"), 1, 1};
            if (auto* mode = collision.param<Unreal::FByteProperty>(STR("ReturnValue"), 0, 1, true))
            {
                collision.invoke(box);
                const auto value = mode->GetPropertyValueInContainer(collision.data.data());
                if (value == 0 || value == 2 || value == 4) continue; // NoCollision, PhysicsOnly, ProbeOnly
            }
            if (auto geometry = volume_geometry(world, actor)) result.push_back(*geometry);
        }
        return result;
    }

    std::optional<Member> member(Unreal::UWorld* world, Unreal::UObject* pawn, Unreal::UObject* save)
    {
        if (!exact(pawn, pawn_class) || !authority(pawn) || pawn->GetWorld() != world ||
            !exact(save, save_class) || object(pawn, STR("Save")) != save || stock::flag(pawn, STR("Dead")) != false)
            return {};
        auto* capsule = object(pawn, STR("CapsuleComponent"));
        auto* movement = object(pawn, STR("CharacterMovement"));
        if (!exact(capsule, capsule_class) || capsule->GetOuterPrivate() != pawn ||
            !exact(movement, movement_class) || movement->GetOuterPrivate() != pawn) return {};
        const auto radius = capsule_size(capsule, STR("/Script/Engine.CapsuleComponent:GetScaledCapsuleRadius"));
        const auto height = capsule_size(capsule, STR("/Script/Engine.CapsuleComponent:GetScaledCapsuleHalfHeight"));
        const auto location = position(static_cast<Unreal::AActor*>(pawn));
        auto* mode = field<Unreal::FByteProperty>(movement, STR("MovementMode"));
        if (!mode || !radius || !height || !(*radius > 0 && *radius <= 100 && *height >= *radius && *height <= 200) ||
            !finite(location)) return {};
        const auto walking = mode->GetPropertyValueInContainer(movement);
        return Member{static_cast<Unreal::AActor*>(pawn), save, movement, location, *radius, *height,
            walking == 1 || walking == 2, party::downed(world, static_cast<Unreal::AActor*>(pawn))}; // Walking or NavWalking
    }

    struct Trace
    {
        Unreal::UObject* library = stock::find(STR("/Script/Engine.Default__KismetSystemLibrary"));
        Unreal::UFunction* function{};
        Unreal::FObjectProperty *context{}, *ignored{};
        Unreal::FStructProperty *start{}, *end{}, *hit{}, *impact{}, *normal{};
        Unreal::FArrayProperty* ignore{};
        Unreal::FBoolProperty *self{}, *result{};
        Unreal::FByteProperty* channel{};
        Unreal::FFloatProperty *radius{}, *half_height{};

        bool bind(bool capsule)
        {
            function = stock::find<Unreal::UFunction>(capsule ?
                STR("/Script/Engine.KismetSystemLibrary:CapsuleTraceSingle") :
                STR("/Script/Engine.KismetSystemLibrary:LineTraceSingle"));
            if (!library || !function || function->GetOuterPrivate() != library->GetClassPrivate() ||
                !function->HasAnyFunctionFlags(Unreal::FUNC_Native) || function->HasAnyFunctionFlags(Unreal::FUNC_Net) ||
                function->GetNumParms() != (capsule ? 15 : 13) || function->GetParmsSize() > 512) return false;
            context = argument(function, STR("WorldContextObject"), 0);
            start = field<Unreal::FStructProperty>(function, STR("Start"));
            end = field<Unreal::FStructProperty>(function, STR("End"));
            hit = field<Unreal::FStructProperty>(function, STR("OutHit"));
            ignore = field<Unreal::FArrayProperty>(function, STR("ActorsToIgnore"));
            ignored = ignore ? Unreal::CastField<Unreal::FObjectProperty>(ignore->GetInner()) : nullptr;
            self = field<Unreal::FBoolProperty>(function, STR("bIgnoreSelf"));
            result = Unreal::CastField<Unreal::FBoolProperty>(function->GetReturnProperty());
            channel = field<Unreal::FByteProperty>(function, STR("TraceChannel"));
            auto* hit_type = stock::find<Unreal::UScriptStruct>(STR("/Script/Engine.HitResult"));
            auto* vector = stock::find<Unreal::UScriptStruct>(STR("/Script/CoreUObject.Vector"));
            auto* normal_type = stock::find<Unreal::UScriptStruct>(STR("/Script/Engine.Vector_NetQuantizeNormal"));
            auto* point_type = stock::find<Unreal::UScriptStruct>(STR("/Script/Engine.Vector_NetQuantize"));
            impact = field<Unreal::FStructProperty>(hit_type, STR("ImpactPoint"));
            normal = field<Unreal::FStructProperty>(hit_type, STR("ImpactNormal"));
            const auto vec = [](Unreal::FStructProperty* value, Unreal::UScriptStruct* type) {
                return value && type && value->GetStruct().Get() == type && value->GetSize() == sizeof(Point);
            };
            if (capsule)
            {
                radius = field<Unreal::FFloatProperty>(function, STR("Radius"));
                half_height = field<Unreal::FFloatProperty>(function, STR("HalfHeight"));
                if (!radius || !half_height) return false;
            }
            return context && vec(start, vector) && vec(end, vector) && hit && hit_type && hit->GetStruct().Get() == hit_type &&
                ignore && ignored && ignored->GetPropertyClass().Get() == stock::find<Unreal::UClass>(STR("/Script/Engine.Actor")) &&
                self && result && channel && vec(impact, point_type) && vec(normal, normal_type);
        }

        bool query(const Member& victim, const Geometry& ground, std::span<const Member> others, const Point& from,
            const Point& to, Point* hit_at = nullptr, Point* hit_normal = nullptr) const
        {
            struct Arguments
            {
                Unreal::FArrayProperty* ignored;
                Unreal::FStructProperty* hit;
                alignas(16) std::array<std::byte, 512> data{};
                ~Arguments()
                {
                    hit->DestroyValue_InContainer(data.data());
                    ignored->DestroyValue_InContainer(data.data());
                }
            } args{ignore, hit};
            auto* data = args.data.data();
            ignore->InitializeValue_InContainer(data);
            hit->InitializeValue_InContainer(data);
            context->SetObjectPropertyValue(context->ContainerPtrToValuePtr<void>(data), victim.pawn);
            std::memcpy(start->ContainerPtrToValuePtr<void>(data), from.data(), sizeof(from));
            std::memcpy(end->ContainerPtrToValuePtr<void>(data), to.data(), sizeof(to));
            channel->SetPropertyValueInContainer(data, 0); // Stock simple recovery trace
            self->SetPropertyValueInContainer(data, true);
            if (radius)
            {
                radius->SetPropertyValueInContainer(data, static_cast<float>(victim.radius));
                half_height->SetPropertyValueInContainer(data, static_cast<float>(victim.height));
            }
            Unreal::FScriptArrayHelper rows(ignore, ignore->ContainerPtrToValuePtr<void>(data));
            ignored->SetObjectPropertyValue(rows.GetRawPtr(rows.AddValue()), ground.volume);
            for (const auto& person : others)
                ignored->SetObjectPropertyValue(rows.GetRawPtr(rows.AddValue()), person.pawn);
            library->ProcessEvent(function, data);
            if (!result->GetPropertyValueInContainer(data)) return false;
            const auto* result_hit = hit->ContainerPtrToValuePtr<void>(data);
            if (hit_at) std::memcpy(hit_at->data(), impact->ContainerPtrToValuePtr<void>(result_hit), sizeof(Point));
            if (hit_normal) std::memcpy(hit_normal->data(), normal->ContainerPtrToValuePtr<void>(result_hit), sizeof(Point));
            return true;
        }
    };

    using Offset = std::array<int, 2>;
    constexpr std::array near_offsets{Offset{110, 0}, Offset{-110, 0}, Offset{0, 110}, Offset{0, -110},
        Offset{115, 115}, Offset{115, -115}, Offset{-115, 115}, Offset{-115, -115}};
    constexpr std::array fallback_offsets{Offset{0, 0}, near_offsets[0], near_offsets[1], near_offsets[2], near_offsets[3],
        near_offsets[4], near_offsets[5], near_offsets[6], near_offsets[7],
        Offset{220, 0}, Offset{-220, 0}, Offset{0, 220}, Offset{0, -220},
        Offset{220, 220}, Offset{220, -220}, Offset{-220, 220}, Offset{-220, -220}};

    bool outside_volume(const Geometry& volume, const Member& victim, const Point& at)
    {
        return std::abs(at[0] - volume.center[0]) > volume.extent[0] + victim.radius ||
            std::abs(at[1] - volume.center[1]) > volume.extent[1] + victim.radius ||
            std::abs(at[2] - volume.center[2]) > volume.extent[2] + victim.height;
    }

    // The authored Crossroads floor clearance only applies to the hazard that caused the fall.
    bool clear_of_hazards(const Member& victim, const Geometry& cause, std::span<const Geometry> hazards, const Point& at)
    {
        if (cause.crossroads && at[2] - victim.height <= cause.center[2] + cause.extent[2] + 400.) return false;
        return outside_volume(cause, victim, at) && std::ranges::none_of(hazards, [&](const Geometry& hazard) {
            return hazard.volume != cause.volume && !outside_volume(hazard, victim, at);
        });
    }

    std::optional<Point> verified_floor(const Member& victim, const Geometry& ground, std::span<const Geometry> hazards,
        std::span<const Member> people,
        const Trace& line, const Trace& capsule, const Point& anchor, std::span<const Offset> offsets, double reach)
    {
        for (const auto& [dx, dy] : offsets)
        {
            const Point from{anchor[0] + dx, anchor[1] + dy, anchor[2] + 140.};
            const Point to{from[0], from[1], anchor[2] - 380.};
            Point at{}, normal{};
            if (!line.query(victim, ground, people, from, to, &at, &normal) || !finite(at) || !finite(normal) ||
                normal[2] < .7 || at[2] > from[2] - 1. || at[2] < to[2]) continue;
            const Point target{from[0], from[1], at[2] + victim.height + 4.};
            if (!clear_of_hazards(victim, ground, hazards, target) || (reach > 0. && distance_squared(target, anchor) > square(reach)) ||
                std::ranges::any_of(people, [&](const Member& other) {
                    return other.pawn != victim.pawn && std::abs(target[2] - other.at[2]) < victim.height + other.height &&
                        square(target[0] - other.at[0]) + square(target[1] - other.at[1]) <
                            square(victim.radius + other.radius + 16.);
                })) continue;
            const Point up{target[0], target[1], target[2] + 2.};
            if (!capsule.query(victim, ground, people, target, up)) return target;
        }
        return {};
    }

    struct Placement { Point at; std::string_view method; };
    std::optional<Placement> safe_spot(Unreal::UWorld* world, const Member& victim, const Geometry& ground,
        std::span<const Geometry> hazards, std::span<const Member> people, Clock::time_point now)
    {
        Trace line, capsule;
        if (!line.bind(false) || !capsule.bind(true)) return {};
        for (const auto& other : people)
            if (other.pawn != victim.pawn && other.grounded && !other.downed)
                if (const auto spot = verified_floor(victim, ground, hazards, people, line, capsule, other.at, near_offsets, 220.))
                    return Placement{*spot, "teammate"};
        for (const auto& prior : resident.ground)
            if (prior.pawn.Get() == victim.pawn && prior.save.Get() == victim.save && prior.sampled + 30s >= now)
                if (const auto spot = verified_floor(victim, ground, hazards, people, line, capsule, prior.at, fallback_offsets, 0.))
                    return Placement{*spot, "last-ground"};
        const auto checked_start = [&](Unreal::AActor* start) -> std::optional<Placement> {
            if (!stock::live_actor(start, world) || start->GetLevel() != object(world, STR("PersistentLevel"))) return {};
            const auto at = position(start);
            if (!finite(at) || (ground.crossroads && distance_squared(at, {-15907.666949, 18404.667169, 617.030527}) > 1.))
                return {};
            const auto spot = verified_floor(victim, ground, hazards, people, line, capsule, at, fallback_offsets, 0.);
            return spot ? std::optional{Placement{*spot, "player-start"}} : std::nullopt;
        };
        if (ground.crossroads) return checked_start(stock::find<Unreal::AActor>(start_path));
        auto* type = stock::find<Unreal::UClass>(STR("/Script/Engine.PlayerStart"));
        if (!type) return {};
        std::vector<Unreal::AActor*> starts;
        Unreal::UGameplayStatics::GetAllActorsOfClass(world, type, starts);
        for (auto* start : starts | std::views::take(32))
            if (auto placement = checked_start(start)) return placement;
        return {};
    }

    const char* relocate(Unreal::UWorld* world, Member& victim, const Geometry& ground,
        std::span<const Geometry> hazards, const Placement& target)
    {
        auto* pawn = victim.pawn;
        auto* health = field<Unreal::FDoubleProperty>(victim.save, STR("PlayerHealth"));
        const auto previous = health ? health->GetPropertyValueInContainer(victim.save) : -1.;
        if (!victim.downed && (!health || !std::isfinite(previous) ||
                !death::resident_passive_fatal(world, pawn, victim.save, false)))
            return "Fall recovery is waiting for the player's fatal-hit state";
        const auto facing = pawn->K2_GetActorRotation();
        if (!finite({facing.GetPitch(), facing.GetYaw(), facing.GetRoll()}))
            return "Fall recovery is waiting for the player's rotation";
        stock::Call stop{victim.movement, STR("/Script/Engine.MovementComponent:StopMovementImmediately"), 0, 0};
        stock::Call update{pawn, STR("/Script/Engine.Actor:ForceNetUpdate"), 0, 0};
        if (!stop.target || !update.target || !pawn->K2_TeleportTo({target.at[0], target.at[1], target.at[2]}, facing))
            return "Fall recovery could not move the player to the verified floor";
        const auto current = member(world, pawn, victim.save);
        if (!current || current->movement != victim.movement ||
            distance_squared(current->at, target.at) > 100. || !clear_of_hazards(*current, ground, hazards, current->at) ||
            is_overlap(ground.box, pawn))
            return "Fall recovery could not verify the player's position after moving";
        stop.invoke(victim.movement);
        if (!victim.downed)
        {
            health->SetPropertyValueInContainer(victim.save, 0.);
            if (health->GetPropertyValueInContainer(victim.save) != 0. ||
                !death::resident_passive_fatal(world, pawn, victim.save, true))
            {
                health->SetPropertyValueInContainer(victim.save, previous);
                return "Fall recovery could not record the player's downed state";
            }
        }
        update.invoke(pawn);
        victim.at = current->at;
        victim.downed = true;
        return nullptr;
    }
}

namespace silverfish::native_kill_volume
{
    void append_resident_host(std::string& frame, const death::ResidentHost& host,
        std::span<const death::ResidentGuest> guests, std::uint64_t party_visit)
    {
        if (!Unreal::IsInGameThreadRaw()) return;
        auto* world = host.world;
        auto* driver = ordinary_driver(world);
        if (!installed() || !authority_enabled || !party_visit || !host.intercept_fatal ||
            !driver || driver != host.driver || object(driver, STR("ServerConnection")) ||
            host.save_scope.empty() || native_save_scope::selected_id() != host.save_scope ||
            guests.size() + 1 > resident.ground.size())
        {
            resident = {};
            return;
        }
        auto* instance = object(world, STR("OwningGameInstance"));
        if (!exact(instance, instance_class) || object(instance, STR("SaveSlot_Ref")) != host.canonical ||
            object(instance, STR("As Player FP")) != host.pawn || object(host.pawn, STR("Controller")) != host.controller)
            return;

        reset_visit(world, driver);
        visit.resident_owned = true;
        if (resident.world.Get() != world || resident.driver.Get() != driver || resident.canonical.Get() != host.canonical ||
            resident.party_visit != party_visit)
        {
            resident = {};
            resident.world = world;
            resident.driver = driver;
            resident.canonical = host.canonical;
            resident.party_visit = party_visit;
        }

        const auto now = Clock::now();
        bool pending{};
        const bool sampling = now >= resident.next_sample;
        const bool service_due = std::ranges::any_of(visit.active,
            [now](const Crossing& event) { return event.sequence > 0 && now >= event.retry; });
        const bool classic = world->GetPathName() == world_path;
        if (sampling)
        {
            if (classic && !resident.volume.Get() && Unreal::UnrealInitializer::ShouldUseHashTables())
                resident.volume = stock::find(volume_path);
            resident.armed = !classic || volume_geometry(world, resident.volume.Get()).has_value();
            resident.next_sample = now + 750ms;
        }
        if (sampling || service_due)
        {
            std::array<Member, 5> people{};
            std::size_t count{};
            const auto add = [&](Unreal::UObject* pawn, Unreal::UObject* save, Unreal::UObject* controller) {
                if (object(pawn, STR("Controller")) != controller || object(controller, STR("Pawn")) != pawn) return;
                if (const auto current = member(world, pawn, save); current &&
                    std::ranges::none_of(std::span{people}.first(count), [pawn](const auto& prior) { return prior.pawn == pawn; }))
                    people[count++] = *current;
            };
            add(host.pawn, host.canonical, host.controller);
            for (const auto& guest : guests) add(guest.pawn, guest.detached, guest.controller);
            auto members = std::span{people}.first(count);
            if (sampling)
            {
                for (const auto& person : members)
                {
                    if (!person.grounded || person.downed || (classic && person.at[2] <= -22074.)) continue;
                    auto row = std::ranges::find_if(resident.ground, [&](const SafeGround& prior) {
                        return prior.pawn.Get() == person.pawn;
                    });
                    if (row == resident.ground.end()) row = std::ranges::find_if(resident.ground, [&](const SafeGround& prior) {
                        return std::ranges::none_of(members, [&](const Member& live) { return live.pawn == prior.pawn.Get(); });
                    });
                    if (row != resident.ground.end()) *row = {person.pawn, person.save, now, person.at};
                }
            }
            // Bounds can change as rooms stream or move. Only enumerate them when a rescue is due.
            const auto hazards = service_due ? active_volumes(world) : std::vector<Geometry>{};
            for (auto& event : visit.active)
            {
                if (!event.sequence || now < event.retry) continue;
                if (!live_crossing(event, world)) { event = {}; continue; }
                auto* volume = event.volume.Get();
                auto* level = volume_level(volume, world);
                if (!level || (level != object(world, STR("PersistentLevel")) &&
                    stock::flag(level, STR("bIsVisible")) != true)) { event = {}; continue; }
                auto victim = std::ranges::find_if(members, [&](const auto& person) { return person.pawn == event.pawn.Get(); });
                if (victim != members.end() && victim->save != event.save.Get())
                {
                    event = {};
                    continue;
                }
                event.retry = now + 750ms;
                event.recovery_wait = "Fall recovery is waiting for a verified player";
                if (victim == members.end()) continue;
                const auto ground = volume_geometry(world, volume);
                event.recovery_wait = "Fall recovery is waiting for the hazard bounds";
                if (!ground) continue;
                const auto placement = safe_spot(world, *victim, *ground, hazards, members, now);
                event.recovery_wait = "Fall recovery found no clear floor near a teammate, the last ground, or a player start";
                if (!placement) continue;
                const bool already_down = victim->downed;
                event.recovery_wait = relocate(world, *victim, *ground, hazards, *placement);
                if (event.recovery_wait) continue;
                auto record = std::ranges::find_if(resident.recovered, [&](const Rescue& prior) {
                    return prior.pawn.Get() == victim->pawn;
                });
                if (record == resident.recovered.end())
                    record = std::ranges::min_element(resident.recovered, {}, &Rescue::sequence);
                *record = {victim->pawn, victim->save, event.sequence, placement->method, placement->at, !already_down,
                    RC::to_utf8_string(volume->GetFullName())};
                event = {};
            }
        }
        auto* volume = visit.volume.Get();
        for (auto& event : visit.active)
        {
            if (!event.sequence) continue;
            if (!live_crossing(event, world)) { event = {}; continue; }
            if (!pending && event.volume.Get()) volume = event.volume.Get();
            pending = true;
            if (now >= event.expires && event.expires != Clock::time_point::min())
            {
                event.expires = Clock::time_point::min();
                resident.warning = event.recovery_wait ? event.recovery_wait : "Fall recovery is waiting to be processed";
                resident.warning_until = now + 4s;
            }
        }
        if (!classic && !volume) return;
        const auto state = pending ? "pending" : resident.armed ? "armed" : "arming";
        const auto map = classic ? std::string{crossroads} : silverfish::session_observation::world_package(world);
        if (map.empty()) return;
        const auto name = volume ? RC::to_utf8_string(volume->GetFullName()) :
            std::string{"KillVolume_BP_C "} + RC::to_utf8_string(volume_path);
        std::format_to(std::back_inserter(frame), "native-kill-volume\t{}\t{}\t{}\t{}\t{}\t-\n",
            map, name, state, visit.overlaps, visit.reloads);
        if (resident.warning && now < resident.warning_until)
            std::format_to(std::back_inserter(frame), "diagnostic\t{}\n", resident.warning);
        for (const auto& result : resident.recovered)
            if (auto* pawn = result.pawn.Get(); result.sequence && stock::live_actor(pawn, world) &&
                result.save.Get() && object(pawn, STR("Save")) == result.save.Get())
                std::format_to(std::back_inserter(frame), "native-kill-volume-recovered\t{}\t{}\t{}\t{:.4f}\t{:.4f}\t{:.4f}\t{}\t{}\n",
                    RC::to_utf8_string(pawn->GetFullName()), result.sequence, result.method,
                    result.at[0], result.at[1], result.at[2], result.health_zero ? "0" : "-", result.volume);
    }
}

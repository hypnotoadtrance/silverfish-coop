// All reports are derived from the stock ladder and player state on the acting seat.
namespace resident_ladder
{
    namespace U = RC::Unreal;
    namespace calls = silverfish::weather_reflection;
    constexpr auto ladder_class = STR("/Game/Classes/Actors/Ladder_BP.Ladder_BP_C");
    constexpr auto attach_call = STR("/Game/Classes/Actors/Ladder_BP.Ladder_BP_C:SendInteractionToActor");
    constexpr auto stop_call = STR("/Game/Classes/Actors/Ladder_BP.Ladder_BP_C:Start/Stop_Climbing");
    constexpr auto box_class = STR("/Script/Engine.BoxComponent");
    using Anchor = std::array<int, 3>;

    struct Ladder
    {
        U::FWeakObjectPtr actor, pawn, save;
        Anchor anchor{};
    };

    struct HostMount
    {
        Ladder ladder;
        std::string visit, release_operation;
    };

    struct GuestEdge
    {
        bool mount{};
        Anchor anchor{};
        std::uint64_t sequence{};
    };

    struct GuestState
    {
        U::FWeakObjectPtr world, pawn, save;
        std::string session, visit, scope;
        Ladder mounted;
        std::deque<GuestEdge> pending;
    };
    thread_local GuestState guest;
    thread_local std::uint64_t sequence{};
    thread_local std::vector<HostMount> host_mounts;
    thread_local std::deque<HostMount> host_releases;
    thread_local U::FWeakObjectPtr host_world, host_driver;

    void clear_guest() { guest = {}; }

    void remember_release(HostMount receipt)
    {
        if (host_releases.size() >= 32) host_releases.pop_front();
        host_releases.push_back(std::move(receipt));
    }

    using calls::flag;
    using calls::live;

    bool standing(U::UObject* pawn, U::UObject* save)
    {
        if (!live(pawn) || !live(save) || calls::object_field(pawn, STR("Save")) != save) return false;
        auto* property = calls::member<U::FDoubleProperty>(save, STR("PlayerHealth"));
        const auto health = property ? property->GetPropertyValueInContainer(save) : 0.;
        return flag(pawn, STR("Dead")) == false && std::isfinite(health) && health > 0.;
    }

    U::UObject* box(U::UWorld* world, U::AActor* ladder)
    {
        auto* type = calls::find<U::UClass>(ladder_class);
        if (!type || !live(ladder) || !ladder->IsA(type) || flag(ladder, STR("bActorIsBeingDestroyed")) != false ||
            !silverfish::native_zone::visible_actor_level(ladder, world)) return nullptr;
        auto* part = calls::object_field(ladder, STR("Box"));
        return live(part) && part->GetOuterPrivate() == ladder && part->GetClassPrivate() == calls::find<U::UClass>(box_class)
            ? part : nullptr;
    }

    std::optional<std::array<double, 3>> vector(U::UObject* part, const U::TCHAR* method)
    {
        calls::Call query{part, method, 1, 24};
        auto* result = query.param<U::FStructProperty>(STR("ReturnValue"), 0, 24, true);
        if (!result || result->GetStruct().Get() != calls::find<U::UScriptStruct>(STR("/Script/CoreUObject.Vector"))) return {};
        query.invoke(part);
        std::array<double, 3> values{};
        std::memcpy(values.data(), result->ContainerPtrToValuePtr<void>(query.data.data()), sizeof(values));
        return std::ranges::all_of(values, [](double item) { return std::isfinite(item); }) ? std::optional{values} : std::nullopt;
    }

    std::optional<Anchor> anchor(U::UObject* box)
    {
        const auto point = vector(box, STR("/Script/Engine.SceneComponent:K2_GetComponentLocation"));
        if (!point || std::ranges::any_of(*point, [](double coordinate) { return std::abs(coordinate) > 1e7; }))
            return {};
        return Anchor{static_cast<int>(std::round((*point)[0])), static_cast<int>(std::round((*point)[1])),
            static_cast<int>(std::round((*point)[2]))};
    }

    bool owns(U::UObject* ladder, U::UObject* pawn)
    {
        return flag(ladder, STR("Stick")) == true && calls::object_field(ladder, STR("PlayerRef")) == pawn;
    }

    template<class Predicate>
    std::optional<Ladder> find_ladder(U::UWorld* world, U::AActor* pawn, U::UObject* save, Predicate matches)
    {
        auto* type = calls::find<U::UClass>(ladder_class);
        if (!type) return {};
        std::vector<U::AActor*> actors;
        U::UGameplayStatics::GetAllActorsOfClass(world, type, actors);
        std::optional<Ladder> found;
        for (auto* actor : actors)
        {
            auto* part = box(world, actor);
            if (!part) continue;
            const auto identity = anchor(part);
            if (!identity || !matches(actor, *identity)) continue;
            if (found) return {}; // Overlapping identities cannot name a unique world ladder.
            found = Ladder{actor, pawn, save, *identity};
        }
        return found;
    }

    bool edge(bool mount, const Anchor& identity)
    {
        if (guest.pending.size() >= 16 || sequence >= (1ull << 53) - 1) return false;
        guest.pending.push_back({mount, identity, ++sequence});
        return true;
    }

    void observe_guest(const observation::Snapshot& scene, const silverfish::native_guest_join::OrdinaryVisit& visit)
    {
        auto* pawn = scene.pawns.front().actor;
        if (guest.world.Get() != scene.world || guest.pawn.Get() != pawn || guest.save.Get() != visit.save ||
            guest.session != visit.session || guest.visit != visit.visit || guest.scope != visit.scope)
            guest = {scene.world, pawn, visit.save, std::string{visit.session}, std::string{visit.visit}, std::string{visit.scope}};

        const auto on_ladder = flag(pawn, STR("OnLadder"));
        if (guest.mounted.pawn.Get() &&
            (on_ladder == false || (on_ladder == true && !owns(guest.mounted.actor.Get(), pawn))))
        {
            if (edge(false, guest.mounted.anchor)) guest.mounted = {};
        }
        if (!guest.mounted.pawn.Get() && on_ladder == true && standing(pawn, visit.save) && guest.pending.size() < 16)
        {
            const auto previous = door_input::peek_resident_interaction();
            if (previous && previous->pawn == pawn && live(previous->component))
            {
                auto* actor = U::Cast<U::AActor>(previous->component->GetOuterPrivate());
                if (auto* part = box(scene.world, actor); part == previous->component && owns(actor, pawn))
                    if (auto identity = anchor(part); identity && edge(true, *identity))
                        guest.mounted = {actor, pawn, visit.save, *identity};
            }
            // The stock game can attach by an overlap or a script as well as a focused press.
            if (!guest.mounted.pawn.Get())
                if (auto mounted = find_ladder(scene.world, pawn, visit.save, [&](auto* actor, Anchor) {
                        return owns(actor, pawn);
                    }); mounted && edge(true, mounted->anchor))
                    guest.mounted = *mounted;
        }

        while (!guest.pending.empty())
        {
            const auto& next = guest.pending.front();
            auto input = resident_input_prefix("native-resident-ladder-input", visit, scene.pawns.front().name);
            input.append(std::format("{}\tladder:{}:{},{},{}\n", next.sequence, next.mount ? "mount" : "release",
                next.anchor[0], next.anchor[1], next.anchor[2]));
            if (!silverfish::local_bridge::queue_input(std::move(input))) return;
            guest.pending.pop_front();
        }
    }

    bool released(U::AActor* actor, U::UObject* pawn)
    {
        if (!flag(actor, STR("Stick")).has_value() || owns(actor, pawn) ||
            flag(pawn, STR("OnLadder")) != false) return false;
        auto* movement = calls::object_field(pawn, STR("CharacterMovement"));
        if (!calls::exact(movement, STR("/Script/Engine.CharacterMovementComponent")) ||
            movement->GetOuterPrivate() != pawn) return false;
        auto* mode = calls::member<U::FByteProperty>(movement, STR("MovementMode"));
        const auto current = mode ? mode->GetPropertyValueInContainer(movement) : 0;
        return current >= 1 && current <= 4; // Standard walking, nav walking, falling, or swimming.
    }

    enum class Release { verified, waiting_for_snap, unverified };

    Release stop(U::UWorld* world, const Ladder& mounted)
    {
        auto* actor = U::Cast<U::AActor>(mounted.actor.Get());
        auto* pawn = U::Cast<U::AActor>(mounted.pawn.Get());
        auto* part = box(world, actor);
        if (!part || !live(pawn) || pawn->GetWorld() != world || !live(mounted.save.Get()) ||
            calls::object_field(pawn, STR("Save")) != mounted.save.Get() || anchor(part) != mounted.anchor)
            return Release::unverified;
        if (released(actor, pawn)) return Release::verified;
        if (!owns(actor, pawn)) return Release::unverified;
        auto* action = calls::find<U::UFunction>(stop_call);
        auto* start = calls::field<U::FBoolProperty>(action, STR("Start"));
        if (!action || !start || action->GetOuterPrivate() != calls::find<U::UClass>(ladder_class) ||
            action->HasAnyFunctionFlags(U::FUNC_Net | U::FUNC_Native) ||
            action->GetNumParms() != 1 || action->GetParmsSize() != 1 || action->GetReturnProperty() ||
            start->GetOffset_Internal() != 0 || !start->HasAnyPropertyFlags(U::CPF_Parm) ||
            start->HasAnyPropertyFlags(U::CPF_OutParm)) return Release::unverified;
        // SnapToLadder keeps CanDismount false while its latent capsule move is running.
        const auto can_dismount = flag(actor, STR("CanDismount"));
        if (!can_dismount) return Release::unverified;
        if (!*can_dismount) return Release::waiting_for_snap;
        std::byte data{};
        start->SetPropertyValueInContainer(&data, false);
        actor->ProcessEvent(action, &data);
        return mounted.actor.Get() == actor && mounted.pawn.Get() == pawn &&
            calls::object_field(pawn, STR("Save")) == mounted.save.Get() &&
            released(actor, pawn) && flag(actor, STR("Stick")) == false ? Release::verified : Release::unverified;
    }

    void maintain_host(const silverfish::native_host_resume::OrdinaryObservation* view)
    {
        auto* world = view && view->connection ? view->connection->world : nullptr;
        auto* driver = world ? view->connection->driver : nullptr;
        if (host_world.Get() != world || host_driver.Get() != driver)
        {
            // An old world may be tearing down. Retire its weak bindings without invoking Blueprint there.
            host_mounts.clear();
            host_releases.clear();
            host_world = world;
            host_driver = driver;
            return;
        }
        if (!world || !view || !view->connection) return;
        const auto& scene = *view->connection;
        std::erase_if(host_mounts, [&](const HostMount& mount) {
            const auto& bound = mount.ladder;
            auto* pawn = bound.pawn.Get();
            if (!live(pawn) || !bound.actor.Get()) return true;
            const auto owner = std::ranges::find(scene.pawns, pawn, &observation::Pawn::actor);
            const bool active = owner != scene.pawns.end() && owner != scene.pawns.begin() &&
                owner->save == bound.save.Get() && standing(pawn, owner->save);
            if (active && !mount.release_operation.empty())
            {
                if (owns(bound.actor.Get(), pawn) && flag(bound.actor.Get(), STR("CanDismount")) == false)
                    return false;
                if (stop(world, bound) != Release::verified) return false;
                remember_release(mount);
                return true;
            }
            if (!owns(bound.actor.Get(), pawn)) return !active || flag(pawn, STR("OnLadder")) == false;
            if (active && flag(pawn, STR("OnLadder")) == true) return false;
            return stop(world, bound) == Release::verified;
        });
    }

    std::string_view apply(const silverfish::native_host_resume::OrdinaryObservation& view,
        std::string_view visit, std::string_view character, std::string_view pawn_name, bool mount,
        const Anchor& identity, std::string_view operation)
    {
        if (!view.roster || !view.connection || view.connection->pawns.empty()) return "ladder_scope_unavailable";
        const auto& scene = *view.connection;
        auto* world = scene.world;
        const auto peers = silverfish::native_host_guest_save::live_guests(
            *view.roster, scene.pawns.front().save, view.scope);
        const auto guest = std::ranges::find(peers, character, &silverfish::native_host_guest_save::LiveGuest::character);
        if (guest == peers.end() || guest->pawn_name != pawn_name || (mount && !standing(guest->pawn, guest->save)))
            return "ladder_guest_unavailable";
        maintain_host(&view);
        const auto same_pawn = [&](const HostMount& row) {
            return row.ladder.pawn.Get() == guest->pawn && row.ladder.save.Get() == guest->save;
        };
        const auto prior = std::ranges::find_if(host_mounts, same_pawn);
        if (!mount)
        {
            if (std::ranges::any_of(host_releases, [&](const HostMount& row) {
                    return same_pawn(row) && row.visit == visit && row.ladder.anchor == identity &&
                        row.release_operation == operation;
                })) return "released";
            HostMount receipt;
            if (prior == host_mounts.end())
            {
                const auto detached = find_ladder(world, guest->pawn, guest->save,
                    [&](auto*, const auto& candidate) { return candidate == identity; });
                if (!detached || !released(U::Cast<U::AActor>(detached->actor.Get()), guest->pawn))
                    return "ladder_stock_release_unverified";
                receipt = {*detached, std::string{visit}, std::string{operation}};
            }
            else
            {
                if (prior->visit != visit || prior->ladder.anchor != identity ||
                    (!prior->release_operation.empty() && prior->release_operation != operation))
                    return "ladder_scope_unavailable";
                prior->release_operation = operation;
                const auto result = stop(world, prior->ladder);
                if (result == Release::waiting_for_snap) return "ladder_stock_release_waiting_snap";
                if (result != Release::verified) return "ladder_stock_release_unverified";
                receipt = std::move(*prior);
                host_mounts.erase(prior);
            }
            remember_release(std::move(receipt));
            return "released";
        }
        if (prior != host_mounts.end())
            return prior->visit == visit && prior->ladder.anchor == identity && prior->release_operation.empty()
                ? "mounted" : "ladder_guest_already_attached";
        if (host_mounts.size() >= observation::host_roster_limit) return "ladder_capacity_unavailable";

        const auto located = find_ladder(world, guest->pawn, guest->save, [&](auto*, const auto& candidate) {
            return candidate == identity;
        });
        if (!located) return "ladder_anchor_unavailable_or_ambiguous";
        auto* actor = U::Cast<U::AActor>(located->actor.Get());
        auto* part = box(world, actor);
        if (owns(actor, guest->pawn) && flag(guest->pawn, STR("OnLadder")) == true)
        {
            host_mounts.push_back({*located, std::string{visit}, {}});
            return "mounted";
        }
        if (!part || flag(actor, STR("Stick")) != false || flag(guest->pawn, STR("OnLadder")) != false)
            return "ladder_unavailable";
        const auto bounds = vector(part, STR("/Script/Engine.BoxComponent:GetScaledBoxExtent"));
        const auto origin = guest->pawn->K2_GetActorLocation();
        const auto lateral = std::hypot(origin.X() - identity[0], origin.Y() - identity[1]);
        const auto height = std::abs(origin.Z() - identity[2]);
        if (!bounds || (*bounds)[2] < 0. || !std::isfinite(lateral) || !std::isfinite(height) ||
            lateral > 350. || height > (*bounds)[2] + 250.) return "ladder_anchor_out_of_scene";

        auto* action = calls::find<U::UFunction>(attach_call);
        auto* player = calls::field<U::FObjectProperty>(action, STR("Player"));
        auto* hit = calls::field<U::FObjectProperty>(action, STR("HitComponent"));
        const auto parameter = [](U::FObjectProperty* property, int offset, U::UClass* type) {
            return property && property->GetOffset_Internal() == offset && property->GetPropertyClass().Get() == type &&
                property->HasAnyPropertyFlags(U::CPF_Parm) && !property->HasAnyPropertyFlags(U::CPF_OutParm);
        };
        if (!action || action->GetOuterPrivate() != calls::find<U::UClass>(ladder_class) ||
            action->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) || action->GetNumParms() != 2 ||
            action->GetParmsSize() != 16 || action->GetReturnProperty() || !parameter(player, 0, guest->pawn->GetClassPrivate()) ||
            !parameter(hit, 8, calls::find<U::UClass>(STR("/Script/Engine.SceneComponent"))))
            return "ladder_stock_mount_schema";
        std::array<U::UObject*, 2> parameters{guest->pawn, part};
        actor->ProcessEvent(action, parameters.data());
        if (!owns(actor, guest->pawn) || flag(guest->pawn, STR("OnLadder")) != true)
        {
            if (owns(actor, guest->pawn)) (void)stop(world, *located);
            return "ladder_stock_mount_unverified";
        }
        host_mounts.push_back({*located, std::string{visit}, {}});
        return "mounted";
    }
}

    void dispatch_resident_ladder(std::int64_t ticket, NativeCommand action,
        std::span<const std::string_view> fields, RC::Unreal::UEngine* engine)
    {
        if (!claim_native_command(ticket, action, fields.size() == 12)) return;
        const auto [scope, visit, area, character, pawn, mode] =
            std::tuple{fields[2], fields[3], fields[4], fields[5], fields[6], fields[7]};
        const auto operation = fields[11];
        auto* world = silverfish::native_title_startup::command_world(engine);
        std::string_view result = "ladder_scope_unavailable";
        const bool mount = mode == "mount";
        // The admitted roster in apply() checks the full character UUID and exact pawn.
        if (world && observation::world_package(world) == area && native_scope_id(scope) && native_scope_id(visit) &&
            native_scope_id(operation) &&
            (mount || mode == "release"))
        {
            const std::array coordinates{title_number<int>(fields[8]), title_number<int>(fields[9]), title_number<int>(fields[10])};
            if (std::ranges::all_of(coordinates, [](const auto& c) { return c && *c >= -10000000 && *c <= 10000000; }))
                if (const auto host = silverfish::native_host_resume::observe_ordinary(world, std::nullopt);
                    host && host->phase == observation::Phase::hosting && host->scope == scope)
                    result = resident_ladder::apply(*host, visit, character, pawn, mount,
                        {*coordinates[0], *coordinates[1], *coordinates[2]}, operation);
        }
        const auto expected = mount ? "mounted" : "released";
        auto reply = std::format("native-resident-ladder-reply\t1\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\n",
            fields[0], scope, visit, area, character, pawn, operation, result == expected ? "accepted" : "error", result);
        publish_reply_frame(ticket, std::make_shared<const std::string>(std::move(reply)));
    }

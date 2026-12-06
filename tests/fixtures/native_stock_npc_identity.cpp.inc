// Included only in the isolated stock zone verification translation unit.
#include "campaign_npc.hpp"
#include "npc_barter.hpp"
#include "stock_prop_motion.hpp"
#include <Unreal/Property/FEnumProperty.hpp>

#ifdef SILVERFISH_PRIVATE_STOCK_FLAYER_ORIGIN
namespace silverfish::campaign_npc
{
    RC::Unreal::AActor* restored_flayer_fixture(RC::Unreal::UWorld*, std::string& source);
    RC::Unreal::AActor* fresh_flayer_fixture(RC::Unreal::UWorld*, std::string& source, std::string& status);
#ifdef SILVERFISH_PRIVATE_STOCK_FLAYER_DELAY
    bool release_fixture_flayer_health(RC::Unreal::UWorld*, std::string_view);
    bool waiting_for_fixture_flayer_health(RC::Unreal::UWorld*, unsigned);
#endif
}
#endif

namespace
{
    namespace npc_identity = silverfish::campaign_npc;
    constexpr std::string_view stock_identity_map = "/Game/Classes/Maps/Maps_OverWorld/Observitory_P";
    constexpr auto stock_identity_npc_asset = STR("/Game/Classes/NPCs/NPC_LoneStalker.NPC_LoneStalker");
    constexpr auto stock_identity_npc_type = STR("/Game/Classes/NPCs/NPC_LoneStalker.NPC_LoneStalker_C");
    constexpr std::string_view stock_flayer_map = "/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P";
    constexpr auto stock_flayer_asset = STR("/Game/Classes/NPCs/NPC_Flayer.NPC_Flayer");
    constexpr auto stock_flayer_type = STR("/Game/Classes/NPCs/NPC_Flayer.NPC_Flayer_C");
    constexpr auto stock_identity_marker_type = STR("/Script/Engine.TargetPoint");
    constexpr std::string_view stock_identity_prefix = "5346434F4F504241525445520000";
    constexpr double stock_identity_height = 262144.0;

    std::string stock_buckshot_fixture(const Seat&, Role, U::AActor*, std::string_view);
    std::string stock_npc_corpse_drag(const Seat&, U::AActor*, bool);
#ifdef SILVERFISH_PRIVATE_STOCK_FLAYER_ORIGIN
    std::string dock_combat_loadout(U::AActor*, std::string_view verb, std::string_view guid, bool host,
        const U::TCHAR* throwable, int utility_slot);
    std::optional<FixtureVector> melee_player_point(std::string_view text);
#endif

    bool stock_buckshot_fixture_enabled()
    {
        return enabled(L"SILVERFISH_COOP_NATIVE_STOCK_BUCKSHOT_PROOF");
    }

    struct StockIdentityWitness
    {
        U::FWeakObjectPtr world, actor, trader;
        std::string key;
        bool spawned{};
        bool retirement_requested{};
    };
    StockIdentityWitness stock_identity_witness;

    bool stock_npc_identity_fixture_enabled()
    {
        static const bool allowed = zone_fixture_enabled() && enabled(L"SILVERFISH_COOP_NATIVE_STOCK_NPC_IDENTITY_PROOF");
        return allowed;
    }

    bool stock_flayer_fixture(U::UWorld* world)
    {
        return enabled(L"SILVERFISH_COOP_NATIVE_STOCK_FLAYER_PROOF") && session::world_package(world) == stock_flayer_map;
    }

    unsigned stock_identity_number(std::string_view key)
    {
        if (!key.starts_with(stock_identity_prefix) || key.size() != stock_identity_prefix.size() + 4) return 0;
        key.remove_prefix(stock_identity_prefix.size());
        if (!std::ranges::all_of(key, [](char digit) {
            return (digit >= '0' && digit <= '9') || (digit >= 'A' && digit <= 'F');
        })) return 0;
        unsigned number{};
        const auto result = std::from_chars(key.data(), key.data() + key.size(), number, 16);
        return result.ec == std::errc{} && result.ptr == key.data() + key.size() ? number : 0;
    }

    struct StockIdentityMarkers
    {
        U::AActor* actor{};
        std::size_t count{};
    };

    std::optional<StockIdentityMarkers> stock_identity_markers(U::UWorld* world, unsigned number)
    {
        auto* type = find<U::UClass>(stock_identity_marker_type);
        if (!type || !number) return {};
        std::vector<U::AActor*> actors;
        U::UGameplayStatics::GetAllActorsOfClass(world, type, actors);
        StockIdentityMarkers result;
        for (auto* actor : actors)
        {
            if (!live(actor) || actor->GetClassPrivate() != type || actor->GetWorld() != world ||
                actor->HasAnyFlags(U::RF_WasLoaded) || !bool_field(actor, STR("bActorIsBeingDestroyed"), false)) continue;
            const auto height = actor->K2_GetActorLocation().Z();
            if (!std::isfinite(height) || std::abs(height - (stock_identity_height + number)) >= .25) continue;
            result.actor = actor;
            ++result.count;
        }
        return result;
    }

    bool stock_identity_actor(U::AActor* actor, U::UWorld* world, int role)
    {
        return stock_actor(actor, world, role) && npc_identity::is_spawned_stock_npc(actor) &&
            actor->GetClassPrivate()->GetPathName() == (stock_flayer_fixture(world) ? stock_flayer_type : stock_identity_npc_type);
    }

    std::optional<int> stock_identity_collision(U::UObject* component)
    {
        silverfish::weather_reflection::Call query{component, STR("/Script/Engine.PrimitiveComponent:GetCollisionEnabled"), 1, 1};
        auto* byte = query.param<U::FByteProperty>(STR("ReturnValue"), 0, 1, true);
        auto* value = query.param<U::FEnumProperty>(STR("ReturnValue"), 0, 1, true);
        if (!byte && (!value || !U::CastField<U::FByteProperty>(value->GetUnderlyingProperty()))) return {};
        query.invoke(component);
        return std::to_integer<int>(query.data[0]);
    }

    std::string stock_identity_corpse(const Seat& seat, U::UWorld* world, U::AActor* actor, bool move)
    {
        namespace motion = silverfish::native_stock_prop_motion;
        namespace barter = silverfish::npc_barter;
        auto* alive_field = field<U::FBoolProperty>(actor, STR("Alive"));
        auto* capsule = object_field(actor, STR("CapsuleComponent"));
        if (!alive_field || !exact(capsule, STR("/Script/Engine.CapsuleComponent")) || capsule->GetOuterPrivate() != actor)
            return "stock_npc_corpse_state_unqualified";
        const auto capsule_mode = stock_identity_collision(capsule);
        if (!capsule_mode) return "stock_npc_corpse_collision_unavailable";
        const auto alive = alive_field->GetPropertyValueInContainer(actor);
        const auto root = actor->K2_GetActorLocation();
        auto* trader = object_field(actor, STR("BarterRef"));
        if (barter::linked_npc(trader, world, false) == actor) stock_identity_witness.trader = trader;
        trader = stock_identity_witness.trader.Get();
        const bool available = exact(trader, barter::trader_class) && trader->GetWorld() == world &&
            bool_field(trader, STR("bActorIsBeingDestroyed"), false);
        auto* box = available ? object_field(trader, STR("Box")) : nullptr;
        auto box_mode = -1;
        if (available)
        {
            if (!exact(box, STR("/Script/Engine.BoxComponent")) || box->GetOuterPrivate() != trader)
                return "stock_npc_corpse_trader_box_unqualified";
            const auto mode = stock_identity_collision(box);
            if (!mode) return "stock_npc_corpse_trader_collision_unavailable";
            box_mode = static_cast<U::AActor*>(trader)->GetActorEnableCollision() ? *mode : 0;
        }
        ObjectArray stack(seat.controller.Get(), STR("MenuStack"));
        auto* widget = stack.at(0);
        const bool trade_menu = trader && exact(widget, barter::screen_class) && object_field(widget, STR("Trader")) == trader;
        FixtureVector position{root.X(), root.Y(), root.Z()};
        if (!alive)
        {
            auto* mesh = motion::corpse_mesh(actor, world);
            int scan{};
            const auto bone = mesh ? motion::corpse_anchor(mesh, -1, scan) : std::nullopt;
            if (!bone) return "stock_npc_corpse_waiting_ragdoll";
            position = bone->position;
            if (move)
            {
                constexpr auto offset = sizeof(FixtureVector);
                constexpr auto velocity = offset + sizeof(U::FName);
                using Call = silverfish::weather_reflection::Call;
                Call name{mesh, STR("/Script/Engine.SkinnedMeshComponent:GetBoneName"), 2, sizeof(int) + sizeof(U::FName)};
                auto* value = name.param<U::FNameProperty>(STR("ReturnValue"), sizeof(int), sizeof(U::FName), true);
                Call impact{mesh, STR("/Script/Engine.PrimitiveComponent:AddImpulse"), 3, velocity + 1};
                if (!value || !name.param<U::FIntProperty>(STR("BoneIndex"), 0, sizeof(int)) ||
                    !impact.structure(STR("Impulse"), 0, offset, STR("/Script/CoreUObject.Vector")) ||
                    !impact.param<U::FNameProperty>(STR("BoneName"), offset, sizeof(U::FName)) ||
                    !impact.set_bool(STR("bVelChange"), velocity, true)) return "stock_npc_corpse_impulse_unavailable";
                name.copy_at(0, bone->bone);
                name.invoke(mesh);
                const auto bone_name = value->GetPropertyValueInContainer(name.data.data());
                if (bone_name.IsNone()) return "stock_npc_corpse_impulse_bone_unavailable";
                impact.copy_at(offset, bone_name);
                // Lift the anchor clear of the floor so the test measures
                // shared body motion rather than friction in the resting pose.
                impact.copy_at(0, FixtureVector{0., -900., 650.});
                impact.invoke(mesh);
                return "stock-npc-corpse-impulsed";
            }
        }
        if (move) return "stock_npc_corpse_waiting_ragdoll";
        return std::format("stock-npc-corpse-state\t{}\t{}\t{}\t{}\t{}\t{:.4f}\t{:.4f}\t{:.4f}\t{:.4f}\t{:.4f}\t{:.4f}",
            RC::to_utf8_string(actor->GetFullName()), alive, *capsule_mode, box_mode, trade_menu,
            root.X(), root.Y(), root.Z(), position[0], position[1], position[2]);
    }

    U::UFunction* stock_identity_no_args(const U::TCHAR* function_path, const U::TCHAR* outer_path)
    {
        auto* call = find<U::UFunction>(function_path);
        return call && call->GetOuterPrivate() == find<U::UClass>(outer_path) &&
            call->HasAnyFunctionFlags(U::FUNC_Native) && !call->GetNumParms() &&
            !call->GetParmsSize() && !call->GetReturnProperty() ? call : nullptr;
    }

    std::vector<U::FVector> stock_identity_spawn_points(U::UWorld* world, U::UClass* type, U::AActor* host,
                                                        U::AActor* guest, double distance_scale = 1.)
    {
        std::vector<U::FVector> positions;
#ifdef SILVERFISH_PRIVATE_STOCK_CRATE
        auto* fire = stock_cook_pot(world);
        const auto target = fire ? stock_cook_target(fire) : std::nullopt;
        auto* defaults = type->GetClassDefaultObject().Get();
        auto* capsule_type = find<U::UClass>(STR("/Script/Engine.CapsuleComponent"));
        auto* capsule = object_field(defaults, STR("CapsuleComponent"));
        if (!cook_calls::valid(capsule) || capsule->GetClassPrivate() != capsule_type)
            capsule = object_field(guest, STR("CapsuleComponent"));
        cook_calls::Call height{capsule, STR("/Script/Engine.CapsuleComponent:GetScaledCapsuleHalfHeight"), 1, 4};
        auto* result = height.param<U::FFloatProperty>(STR("ReturnValue"), 0, 4, true);
        CrateFixtureFloor floor;
        const bool flayer = stock_flayer_fixture(world);
        if ((!flayer && !target) || !capsule_type || !capsule || capsule->GetClassPrivate() != capsule_type ||
            !result || !floor.qualified())
            return positions;
        height.invoke(capsule);
        const auto half_height = result->GetPropertyValueInContainer(height.data.data());
        if (!std::isfinite(half_height) || half_height < 20 || half_height > 150) return positions;

        // Use the same authored outdoor campfire and local floor ray as Eat All.
        // Keep the cook approach positions available for the subsequent barter test.
        const auto origin = guest->K2_GetActorLocation();
        const auto point = flayer ? FixtureVector{origin.X(), origin.Y(), origin.Z()} : target->center;
        constexpr std::array offsets{
            std::array{0., -240.}, std::array{-240., 0.}, std::array{0., 240.}, std::array{240., 0.},
            std::array{-205., -205.}, std::array{-205., 205.}, std::array{205., -205.}, std::array{205., 205.},
            std::array{0., -145.}, std::array{-145., 0.}, std::array{0., 145.}, std::array{145., 0.},
        };
        for (const auto& offset : offsets)
        {
            const auto x = point[0] + distance_scale * offset[0], y = point[1] + distance_scale * offset[1];
            const auto ground = floor.ground(guest, host, fire, x, y, point[2] + 250., point[2] - 380.);
            if (!ground) continue;
            const auto z = *ground + half_height + 2.;
            if (std::abs(z - point[2]) <= 190.) positions.emplace_back(x, y, z);
        }
#endif
        return positions;
    }

    std::string stock_identity_spawn(const Seat& seat, U::UWorld* world,
        StockIdentityWitness& witness = stock_identity_witness)
    {
        const bool flayer = stock_flayer_fixture(world);
        auto* type = load_fixture_item_class(flayer ? stock_flayer_type : stock_identity_npc_type,
            flayer ? stock_flayer_asset : stock_identity_npc_asset);
        if (!type || !type->IsChildOf(find<U::UClass>(STR("/Script/Engine.Character"))))
            return "stock_npc_identity_class_unavailable";
        const auto roster = session::observe_host_roster(world, session::world_package(world), seat.controller.Get(),
            U::Cast<U::AActor>(seat.pawn.Get()), 1);
        if (!roster.roster || roster.roster->guests.size() != 1 ||
            roster.roster->guests.front().state != session::RosterMemberState::ready)
            return "stock_npc_identity_waiting_roster";
        auto* local = roster.roster->pawn;
        auto* peer = roster.roster->guests.front().pawn;
        const auto positions = stock_identity_spawn_points(world, type, local, peer);
        if (positions.empty()) return "stock_npc_identity_spawn_floor_unavailable";
        constexpr auto movement_type = STR("/Script/Engine.CharacterMovementComponent");
        constexpr auto controller_type = STR("/Script/Engine.Controller");
        auto* disable = stock_identity_no_args(STR("/Script/Engine.CharacterMovementComponent:DisableMovement"), movement_type);
        auto* stop = stock_identity_no_args(STR("/Script/Engine.Controller:StopMovement"), controller_type);
        if (!disable) return "stock_npc_identity_movement_function_unavailable";
        if (!stop) return "stock_npc_identity_controller_function_unavailable";

        // ESpawnActorCollisionHandlingMethod::AdjustIfPossibleButDontSpawnIfColliding.
        constexpr std::uint8_t safe_spawn = 3;
        U::AActor* actor{};
        for (const auto& position : positions)
        {
            actor = stock_weather_spawn(world, local, type, position, safe_spawn, [](U::AActor*) { return true; });
            if (actor) break;
        }
        if (!live(actor)) return "stock_npc_identity_spawn_collision_unavailable";
        if (!stock_identity_actor(actor, world, 3) || !bool_field(actor, STR("Alive"), true))
        {
            if (stock_actor(actor, world, 3)) actor->K2_DestroyActor();
            return "stock_npc_identity_spawn_unqualified";
        }
        auto* movement = object_field(actor, STR("CharacterMovement"));
        auto* controller = object_field(actor, STR("Controller"));
        if (!live(movement) || !movement->IsA(find<U::UClass>(movement_type)) ||
            (controller && (!live(controller) || !controller->IsA(find<U::UClass>(controller_type)))))
        {
            if (stock_actor(actor, world, 3)) actor->K2_DestroyActor();
            return "stock_npc_identity_spawn_unqualified";
        }
        movement->ProcessEvent(disable, nullptr);
        if (controller) controller->ProcessEvent(stop, nullptr);
        witness.actor = actor;
        witness.spawned = true;
        return "stock_npc_identity_waiting_marker";
    }

    std::string stock_npc_identity_fixture_run(const Seat& seat, const ZoneFixtureRequest& request, Role role)
    {
        auto* world = U::Cast<U::UWorld>(seat.world.Get());
        if (!stock_npc_identity_fixture_enabled() || !U::IsInGameThreadRaw() || !live(world) ||
            (session::world_package(world) != stock_identity_map && !stock_flayer_fixture(world)))
            return "stock_npc_identity_wrong_scene";
        auto& witness = stock_identity_witness;
        if (witness.world.Get() != world)
        {
            witness = {};
            witness.world = world;
        }
        auto* actor = U::Cast<U::AActor>(witness.actor.Get());
        const auto ready_row = [&](std::string_view operation, std::string_view key, U::AActor* member) {
            return std::format("stock-npc-identity-{}\t{}\t{}\t{}", operation, key,
                RC::to_utf8_string(member->GetClassPrivate()->GetPathName()), RC::to_utf8_string(member->GetPathName()));
        };
#ifdef SILVERFISH_PRIVATE_STOCK_FLAYER_ORIGIN
        const std::string_view request_text{request.pawn};
#ifdef SILVERFISH_PRIVATE_STOCK_FLAYER_DELAY
        constexpr std::string_view health_request{"natural-baseline|"};
        if (stock_flayer_fixture(world) && request_text.starts_with(health_request) &&
            request.action == (role == Role::host ? 75 : 76))
        {
            const auto key = request_text.substr(health_request.size());
            if (role == Role::host)
                return npc_identity::release_fixture_flayer_health(world, key)
                    ? "stock-flayer-health-released" : "stock_flayer_fixture_health_release_unqualified";
            if (npc_identity::resolve_resident_npc(world, key))
                return "stock_flayer_fixture_bound_before_health";
            return npc_identity::waiting_for_fixture_flayer_health(world, stock_identity_number(key))
                ? "stock-flayer-health-deferred" : "stock_flayer_fixture_waiting_health_identity";
        }
#endif
        const bool approach_request = request_text.starts_with("natural-approach|");
        if (stock_flayer_fixture(world) && (approach_request || request_text.starts_with("natural-status|")) &&
            request.action == (role == Role::host ? 75 : 76))
        {
            auto* pawn = U::Cast<U::AActor>(seat.pawn.Get());
            if (role == Role::host)
            {
                const auto roster = session::observe_host_roster(world, stock_flayer_map, seat.controller.Get(), pawn, 1);
                if (!roster.roster || roster.roster->guests.size() != 1 ||
                    roster.roster->guests.front().state != session::RosterMemberState::ready)
                    return "stock_flayer_fixture_waiting_detached_guest";
                pawn = roster.roster->guests.front().pawn;
            }
            if (!stock_actor(pawn, world, role == Role::host ? 3 : 2))
                return "stock_flayer_fixture_approach_unavailable";
            if (approach_request)
            {
                const auto target = melee_player_point(request_text.substr(17));
                if (!target) return "stock_flayer_fixture_approach_unavailable";
                if (!pawn->K2_TeleportTo({(*target)[0], (*target)[1], (*target)[2]}, pawn->K2_GetActorRotation()))
                    return "stock_flayer_fixture_approach_blocked";
                return "stock-flayer-guest-approached";
            }
            const auto point = pawn->K2_GetActorLocation();
            const auto key = request_text.substr(15);
            const auto number = stock_identity_number(key);
            const auto marker = stock_identity_markers(world, number);
            auto* owner = marker ? object_field(marker->actor, STR("Owner")) : nullptr;
            auto row = std::format("stock-flayer-status\t{:.1f},{:.1f},{:.1f}\tmarkers={}\towner={}\tbound={}\tcorpse={}",
                point.X(), point.Y(), point.Z(), marker ? marker->count : 0, live(owner) ? RC::to_utf8_string(owner->GetName()) : "-",
                npc_identity::resolve_resident_npc(world, key) != nullptr, npc_identity::resolve_resident_corpse(world, number) != nullptr);
            std::vector<U::AActor*> flayers;
            if (auto* type = find<U::UClass>(stock_flayer_type))
                U::UGameplayStatics::GetAllActorsOfClass(world, type, flayers);
            for (auto* flayer : flayers)
            {
                if (!live(flayer)) continue;
                const auto location = flayer->K2_GetActorLocation();
                const auto distance = std::hypot(location.X() - point.X(), location.Y() - point.Y(), location.Z() - point.Z());
                auto* actor_role = field<U::FByteProperty>(flayer, STR("Role"));
                auto* remote_role = field<U::FByteProperty>(flayer, STR("RemoteRole"));
                auto* health = field<U::FDoubleProperty>(flayer, STR("Health"));
                auto* credit = object_field(flayer, STR("LastDamagedMe"));
                row += std::format("\t{}:role={}:remote={}:distance={:.0f}:alive={}:health={:.1f}:credit={}",
                    RC::to_utf8_string(flayer->GetName()),
                    actor_role ? actor_role->GetPropertyValueInContainer(flayer) : -1,
                    remote_role ? remote_role->GetPropertyValueInContainer(flayer) : -1, distance,
                    bool_field(flayer, STR("Alive"), true), health ? health->GetPropertyValueInContainer(flayer) : -1.,
                    credit == pawn ? "guest" : live(credit) ? "other" : "-");
                if (row.size() > 900) break;
            }
            return row;
        }
        if (stock_flayer_fixture(world) && request_text.starts_with("natural-loadout|") &&
            request.action == (role == Role::host ? 75 : 76))
        {
            const auto split = request_text.find('|', 16);
            if (split == request_text.npos) return "stock_flayer_fixture_loadout_invalid";
            const auto verb = request_text.substr(16, split - 16);
            const auto guid = request_text.substr(split + 1);
            auto* local = U::Cast<U::AActor>(seat.pawn.Get());
            if (role != Role::host) return dock_combat_loadout(local, verb, guid, false, nullptr, 4);
            const auto roster = session::observe_host_roster(world, stock_flayer_map, seat.controller.Get(), local, 1);
            if (!roster.roster || roster.roster->guests.size() != 1 ||
                roster.roster->guests.front().state != session::RosterMemberState::ready)
                return "stock_flayer_fixture_waiting_detached_guest";
            return dock_combat_loadout(roster.roster->guests.front().pawn, verb, guid, true, nullptr, 4);
        }
        if (stock_flayer_fixture(world) && (request_text == "natural-flayer" || request_text == "spawned-flayer") &&
            request.action == 75 && role == Role::host)
        {
            std::string source, status{"stock_flayer_fixture_waiting_cohort"};
            const bool fresh = request_text == "spawned-flayer";
            auto* natural = fresh ? npc_identity::fresh_flayer_fixture(world, source, status)
                                  : npc_identity::restored_flayer_fixture(world, source);
            if (!natural) return status;
            const auto key = npc_identity::resident_npc_key(world, natural);
            if (key.empty()) return "stock_npc_identity_waiting_marker";
            if ((witness.actor.Get() && witness.actor.Get() != natural) || !stock_identity_actor(natural, world, 3) ||
                npc_identity::resolve_resident_npc(world, key) != natural) return "stock_flayer_fixture_cohort_changed";
            auto* pawn = U::Cast<U::AActor>(seat.pawn.Get());
            const auto positions = stock_identity_spawn_points(world, pawn->GetClassPrivate(), pawn, natural, 5.);
            if (positions.empty()) return "stock_flayer_fixture_approach_floor_unavailable";
            const auto& approach = positions.front();
            witness.actor = natural;
            witness.key = key;
            return ready_row("ready", key, natural) + std::format("\t{}\t{:.3f},{:.3f},{:.3f}", source,
                approach.X(), approach.Y(), approach.Z());
        }
#endif
        if (request.action == 75 && role == Role::host)
        {
            if (witness.retirement_requested) return "stock_npc_identity_already_retired";
            if (!witness.spawned) return stock_identity_spawn(seat, world);
            if (!stock_identity_actor(actor, world, 3)) return "stock_npc_identity_spawn_lost";
            const auto key = npc_identity::resident_npc_key(world, actor);
            if (key.empty()) return "stock_npc_identity_waiting_marker";
            const auto marker = stock_identity_markers(world, stock_identity_number(key));
            if (!marker || marker->count != 1 || !stock_actor(marker->actor, world, 3) ||
                object_field(marker->actor, STR("Owner")) != actor || npc_identity::resolve_resident_npc(world, key) != actor ||
                (!witness.key.empty() && witness.key != key)) return "stock_npc_identity_host_binding_mismatch";
            witness.key = key;
            return ready_row("ready", key, actor);
        }

        const std::string_view payload{request.pawn};
        if (const auto separator = payload.find('|'); separator != std::string_view::npos &&
            (stock_flayer_fixture(world) || enabled(L"SILVERFISH_COOP_NATIVE_STOCK_SPAWNED_NPC_SHOT_PROOF")))
        {
            const auto key = payload.substr(0, separator), verb = payload.substr(separator + 1);
            const auto number = stock_identity_number(key);
            const auto contact = std::format("npc:{}", number);
            if (request.action == 76 && role == Role::client && witness.key == key && verb.starts_with("flight|"))
            {
                const auto id = verb.substr(7);
                std::uint64_t sequence{};
                const auto [end, error] = std::from_chars(id.data(), id.data() + id.size(), sequence);
                if (error != std::errc{} || end != id.data() + id.size())
                    return "stock_npc_identity_shot_flight_identifier";
                return silverfish::native_guest_primary_input::read_projectile_fixture_flight(sequence);
            }
            if (verb.starts_with("buckshot-") && stock_buckshot_fixture_enabled())
            {
                const bool host = role == Role::host;
                if (!number || witness.key != key || witness.retirement_requested || request.action != (host ? 77 : 76) ||
                    !stock_identity_actor(actor, world, host ? 3 : 1) ||
                    (npc_identity::resolve_resident_npc(world, key) != actor &&
                     npc_identity::resolve_resident_corpse(world, number) != actor))
                    return "stock_buckshot_fixture_target_binding_lost";
                return stock_buckshot_fixture(seat, role, actor, verb);
            }
            if (!number || witness.key != key || witness.retirement_requested ||
                !stock_identity_actor(actor, world, role == Role::host ? 3 : 1) ||
                (npc_identity::resolve_resident_npc(world, key) != actor &&
                 npc_identity::resolve_resident_corpse(world, number) != actor))
                return "stock_npc_identity_shot_target_unavailable";

            if (request.action == (role == Role::host ? 77 : 76) &&
                (verb == "corpse-state" || (role == Role::host && verb == "corpse-impulse")))
                return stock_identity_corpse(seat, world, actor, verb == "corpse-impulse");
            if (request.action == 77 && role == Role::host && stock_flayer_fixture(world) &&
                (verb == "corpse-grab" || verb == "corpse-release"))
                return stock_npc_corpse_drag(seat, actor, verb == "corpse-release");

            if (request.action == 77 && role == Role::host && (verb == "health" || verb == "stage-host-survival"))
            {
                const auto roster = session::observe_host_roster(world, session::world_package(world), seat.controller.Get(),
                    U::Cast<U::AActor>(seat.pawn.Get()), 1);
                auto* health = field<U::FDoubleProperty>(actor, STR("Health"));
                if (!roster.roster || roster.roster->guests.size() != 1 || !health ||
                    roster.roster->guests.front().state != session::RosterMemberState::ready)
                    return "stock_npc_identity_shot_health_unavailable";
                if (verb == "stage-host-survival" && bool_field(actor, STR("Alive"), true))
                {
                    auto* source = field<U::FObjectProperty>(actor, STR("LastDamagedMe"));
                    if (!source) return "stock_npc_identity_shot_credit_unavailable";
                    health->SetPropertyValueInContainer(actor, 2000.);
                    source->SetObjectPropertyValue(source->ContainerPtrToValuePtr<void>(actor), nullptr);
                    if (object_field(actor, STR("LastDamagedMe"))) return "stock_npc_identity_shot_credit_reset_failed";
                }
                const auto value = health->GetPropertyValueInContainer(actor);
                if (!std::isfinite(value)) return "stock_npc_identity_shot_health_unavailable";
                const auto credit = object_field(actor, STR("LastDamagedMe")) == roster.roster->guests.front().pawn;
                return std::format("stock-npc-identity-health\t{}\t{:.8f}\t{}", contact, value, credit ? 1 : 0);
            }
            if (silverfish::native_guest_item::shared_contact_identity(actor) != contact ||
                !bool_field(actor, STR("Alive"), true)) return "stock_npc_identity_shot_target_unavailable";
            const bool fatal = verb.starts_with("fatal-fire|");
            if (request.action == 76 && role == Role::client && (fatal || verb.starts_with("fire|")))
            {
                auto* pawn = seat.pawn.Get();
                auto* held = object_field(pawn, STR("EquipedItem"));
                if (!live(held) || held->GetClassPrivate()->GetPathName() != quick_slot_pistol)
                    return "stock_npc_identity_shot_sidearm_unavailable";
                if (fatal && !silverfish::native_guest_primary_input::arm_spawned_defeat_fixture(actor))
                    return "stock_npc_identity_guest_health_unavailable";
                const auto shot = silverfish::native_guest_primary_input::press_ordinary_fixture(
                    pawn, object_field(pawn, STR("Save")), verb.substr(verb.find('|') + 1), actor, fatal);
                if (!shot.accepted) return std::string{shot.message};
                return std::format("stock-npc-identity-shot\t{}\t{}\t{}\t{}", contact, shot.sequence, shot.before, shot.after);
            }
            return "stock_npc_identity_shot_wrong_action";
        }

        const auto number = stock_identity_number(request.pawn);
        if (!number) return "stock_npc_identity_wrong_key";
        if (request.action == 76 && role == Role::client)
        {
            auto* replica = npc_identity::resolve_resident_npc(world, request.pawn);
            if (!replica) return "stock_npc_identity_waiting_replica";
            const auto marker = stock_identity_markers(world, number);
            if (!marker || marker->count != 1 || !stock_actor(marker->actor, world, 1) ||
                object_field(marker->actor, STR("Owner")) != replica || !stock_identity_actor(replica, world, 1) ||
                npc_identity::resident_npc_key(world, replica) != request.pawn ||
                (!witness.key.empty() && (witness.key != request.pawn || actor != replica)))
                return "stock_npc_identity_guest_binding_mismatch";
            witness.actor = replica;
            witness.key = request.pawn;
            return ready_row("observed", request.pawn, replica);
        }

        if (witness.key != request.pawn) return "stock_npc_identity_unseen_key";
        if (request.action == 77 && role == Role::host)
        {
            if (!witness.retirement_requested)
            {
                if (!stock_identity_actor(actor, world, 3) ||
                    (npc_identity::resolve_resident_npc(world, request.pawn) != actor &&
                     npc_identity::resolve_resident_corpse(world, number) != actor))
                    return "stock_npc_identity_host_binding_lost";
                witness.retirement_requested = true;
                actor->K2_DestroyActor();
            }
        }
        else if (request.action != 78 || role != Role::client) return "stock_npc_identity_wrong_action";

        const auto marker = stock_identity_markers(world, number);
        const int expected_role = role == Role::host ? 3 : 1;
        if (!marker || marker->count || npc_identity::resolve_resident_npc(world, request.pawn) ||
            stock_identity_actor(U::Cast<U::AActor>(witness.actor.Get()), world, expected_role))
            return "stock_npc_identity_waiting_retirement";
        return std::format("stock-npc-identity-retired\t{}", request.pawn);
    }
}

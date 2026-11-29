// Included only in the isolated stock zone verification translation unit.
#include "campaign_npc.hpp"

namespace
{
    namespace npc_identity = silverfish::campaign_npc;
    constexpr std::string_view stock_identity_map = "/Game/Classes/Maps/Maps_OverWorld/Observitory_P";
    constexpr auto stock_identity_template = STR("/Game/Classes/Maps/Maps_OverWorld/Observitory_P.Observitory_P:"
        "PersistentLevel.NPC_LoneStalker_C_0");
    constexpr auto stock_identity_npc_type = STR("/Game/Classes/NPCs/NPC_LoneStalker.NPC_LoneStalker_C");
    constexpr auto stock_identity_marker_type = STR("/Script/Engine.TargetPoint");
    constexpr std::string_view stock_identity_prefix = "5346434F4F504241525445520000";
    constexpr double stock_identity_height = 262144.0;

    struct StockIdentityWitness
    {
        U::FWeakObjectPtr world, actor;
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
            actor->GetClassPrivate()->GetPathName() == stock_identity_npc_type;
    }

    U::UFunction* stock_identity_no_args(const U::TCHAR* function_path, const U::TCHAR* outer_path)
    {
        auto* call = find<U::UFunction>(function_path);
        return call && call->GetOuterPrivate() == find<U::UClass>(outer_path) &&
            call->HasAnyFunctionFlags(U::FUNC_Native) && !call->GetNumParms() &&
            !call->GetParmsSize() && !call->GetReturnProperty() ? call : nullptr;
    }

    std::string stock_identity_spawn(const Seat& seat, U::UWorld* world)
    {
        const auto roster = session::observe_host_roster(world, stock_identity_map, seat.controller.Get(),
            U::Cast<U::AActor>(seat.pawn.Get()), 1);
        if (!roster.roster || roster.roster->guests.size() != 1 ||
            roster.roster->guests.front().state != session::RosterMemberState::ready)
            return "stock_npc_identity_waiting_roster";
        auto* original = U::Cast<U::AActor>(find<U::UObject>(stock_identity_template));
        if (!live(original)) return "stock_npc_identity_template_unavailable";
        if (!stock_actor(original, world, 3) || original->GetPathName() != stock_identity_template ||
            !original->HasAnyFlags(U::RF_WasLoaded) || original->GetClassPrivate()->GetPathName() != stock_identity_npc_type)
            return "stock_npc_identity_template_unqualified";
        constexpr auto movement_type = STR("/Script/Engine.CharacterMovementComponent");
        constexpr auto controller_type = STR("/Script/Engine.Controller");
        auto* disable = stock_identity_no_args(STR("/Script/Engine.CharacterMovementComponent:DisableMovement"), movement_type);
        auto* stop = stock_identity_no_args(STR("/Script/Engine.Controller:StopMovement"), controller_type);
        if (!disable) return "stock_npc_identity_movement_function_unavailable";
        if (!stop) return "stock_npc_identity_controller_function_unavailable";

        const auto origin = original->K2_GetActorLocation();
        const auto facing = original->K2_GetActorRotation();
        // The portable roaming barter proof used this exact point next to the placed NPC.
        const U::FVector position{origin.X() + 120, origin.Y() + 50, origin.Z() + 15};
        auto* actor = world->SpawnActor(original->GetClassPrivate(), &position, &facing);
        if (!live(actor)) return "stock_npc_identity_spawn_failed";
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
        stock_identity_witness.actor = actor;
        stock_identity_witness.spawned = true;
        return "stock_npc_identity_waiting_marker";
    }

    std::string stock_npc_identity_fixture_run(const Seat& seat, const ZoneFixtureRequest& request, Role role)
    {
        auto* world = U::Cast<U::UWorld>(seat.world.Get());
        if (!stock_npc_identity_fixture_enabled() || !U::IsInGameThreadRaw() || !live(world) ||
            session::world_package(world) != stock_identity_map)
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
                    npc_identity::resolve_resident_npc(world, request.pawn) != actor)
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

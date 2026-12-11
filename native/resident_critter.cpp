#include "resident_critter.hpp"

#include "session_observation.hpp"
#include "stock_actor_reference.hpp"
#include "weather_reflection.hpp"
#include "zone_exit.hpp"

#include <Unreal/FWeakObjectPtr.hpp>
#include <Unreal/Hooks.hpp>
#include <Unreal/UnrealInitializer.hpp>
#include <Unreal/World.hpp>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <deque>
#include <unordered_map>

namespace
{
    namespace U = RC::Unreal;
    namespace Hook = U::Hook;
    namespace engine = silverfish::weather_reflection;
    namespace observation = silverfish::session_observation;
    namespace critter = silverfish::resident_critter;
    using Iteration = Hook::TCallbackIterationData<void>;
    using Clock = std::chrono::steady_clock;
    constexpr auto critter_class = STR("/Game/Classes/Ambiant_FX/Critter_Master_BP.Critter_Master_BP_C");
    constexpr auto marker_class = STR("/Script/Engine.TargetPoint");
    constexpr auto actor_class = STR("/Script/Engine.Actor");
    constexpr auto statics_class = STR("/Script/Engine.Default__GameplayStatics");
    constexpr auto stock_item_class = STR("/Game/Classes/Items/Item_Master_BP.Item_Master_BP_C");
    constexpr std::string_view prefix = "critter:";
    constexpr double marker_height = 327680.0;
    constexpr unsigned maximum_number = 65535;
    constexpr std::size_t capacity = 512;
    constexpr auto refresh_interval = std::chrono::milliseconds(50);
    constexpr auto retry_interval = std::chrono::milliseconds(125);
    constexpr auto registration_lifetime = std::chrono::seconds(12);

    struct Recipe
    {
        const U::TCHAR* type;
        const U::TCHAR* function;
        const U::TCHAR* cargo;
        std::string_view wire_item;
    };

    constexpr std::array recipes{
        Recipe{STR("/Game/Classes/Ambiant_FX/Critter_Frog_BP.Critter_Frog_BP_C"),
            STR("/Game/Classes/Ambiant_FX/Critter_Frog_BP.Critter_Frog_BP_C:SendInteractionToActor"),
            STR("/Game/Classes/Items/Item_LiveFrog.Item_LiveFrog_C"), "/Game/Classes/Items/Item_LiveFrog.Item_LiveFrog_C"},
        Recipe{STR("/Game/Classes/Ambiant_FX/Critter_Weta_BP.Critter_Weta_BP_C"),
            STR("/Game/Classes/Ambiant_FX/Critter_Weta_BP.Critter_Weta_BP_C:SendInteractionToActor"),
            STR("/Game/Classes/Items/Item_LiveWeta.Item_LiveWeta_C"), "/Game/Classes/Items/Item_LiveWeta.Item_LiveWeta_C"},
        Recipe{STR("/Game/Classes/Ambiant_FX/Critter_Beetle_BP.Critter_Beetle_BP_C"),
            STR("/Game/Classes/Ambiant_FX/Critter_Beetle_BP.Critter_Beetle_BP_C:SendInteractionToActor"),
            STR("/Game/Classes/Items/Item_DeadBeetle.Item_DeadBeetle_C"), "/Game/Classes/Items/Item_DeadBeetle.Item_DeadBeetle_C"},
    };

    struct Binding
    {
        U::FWeakObjectPtr actor, marker;
        const Recipe* recipe{};
        bool claimed{};
    };

    struct Candidate
    {
        U::FWeakObjectPtr actor;
        Clock::time_point retry, expires;
    };

    struct Visit
    {
        U::FWeakObjectPtr world, driver, server, local, controller, base, marker_type;
        observation::Seat seat{};
        std::string map;
        bool censused{};
        Clock::time_point next_update{};
        std::deque<Candidate> pending;
        std::deque<U::FWeakObjectPtr> dead_markers;
        std::deque<unsigned> movement;
        std::unordered_map<unsigned, Binding> entries;
        std::unordered_map<U::UObject*, unsigned> references;
    };

    Visit visit;
    U::FWeakObjectPtr serial_world;
    unsigned serial{};
    std::array hooks{Hook::ERROR_ID, Hook::ERROR_ID, Hook::ERROR_ID};

    auto* world() { return U::Cast<U::UWorld>(visit.world.Get()); }

    int role(U::UObject* actor)
    {
        auto* field = engine::member<U::FByteProperty>(actor, STR("Role"));
        return field ? field->GetPropertyValueInContainer(actor) : 0;
    }

    bool is_host() { return visit.seat == observation::Seat::host; }

    bool current(U::UWorld* expected)
    {
        auto* driver = visit.driver.Get();
        auto* server = visit.server.Get();
        auto* local = visit.local.Get();
        auto* controller = visit.controller.Get();
        return expected && world() == expected && engine::live(driver) && engine::live_actor(local, expected) &&
            engine::object_field(expected, STR("NetDriver")) == driver &&
            engine::object_field(driver, STR("World")) == expected &&
            engine::member<U::FObjectProperty>(driver, STR("ServerConnection")) &&
            engine::object_field(driver, STR("ServerConnection")) == server &&
            (is_host() ? !server : engine::live(server) && engine::object_field(server, STR("Driver")) == driver) &&
            engine::object_field(controller, STR("Pawn")) == local &&
            engine::object_field(local, STR("Controller")) == controller &&
            engine::read_bool(local, STR("/Script/Engine.Pawn:IsLocallyControlled")) == true;
    }

    const Recipe* stock_recipe(U::UObject* actor, U::UFunction* exact_call = nullptr)
    {
        auto* base = visit.base.Get();
        if (!base) base = engine::find<U::UClass>(critter_class);
        if (!engine::live(actor) || !base || !actor->IsA(static_cast<U::UClass*>(base))) return nullptr;
        static const U::FName interaction{STR("SendInteractionToActor"), U::FNAME_Find};
        auto* behavior = actor->GetClassPrivate()->GetFunctionByNameInChain(interaction);
        if (!behavior || (exact_call && behavior != exact_call)) return nullptr;
        for (const auto& recipe : recipes)
        {
            auto* expected = engine::find<U::UClass>(recipe.type);
            if (expected && actor->IsA(expected) && behavior->GetOuterPrivate() == expected &&
                behavior == engine::find<U::UFunction>(recipe.function)) return &recipe;
        }
        return nullptr;
    }

    bool body_in_level(U::AActor* actor, U::UWorld* expected, bool require_visible)
    {
        // Streamed actors can report the sublevel asset world through GetWorld.
        // The active world still owns their loaded level.
        return engine::live(actor) && engine::flag(actor, STR("bActorIsBeingDestroyed")) == false &&
            (require_visible ? silverfish::native_zone::visible_actor_level(actor, expected)
                             : silverfish::native_zone::loaded_actor_level(actor, expected));
    }

    bool collectible(U::AActor* actor, U::UWorld* expected, int local_role)
    {
        if (!body_in_level(actor, expected, true) || role(actor) != local_role) return false;
        auto* health = engine::member<U::FDoubleProperty>(actor, STR("Health"));
        const auto value = health ? health->GetPropertyValueInContainer(actor) : 0.;
        return std::isfinite(value) && value > 0.;
    }

    bool set_bool(U::UObject* actor, const U::TCHAR* function, const U::TCHAR* argument, bool value)
    {
        engine::Call call{actor, function, 1, 1};
        if (!call.set_bool(argument, 0, value)) return false;
        call.invoke(actor);
        return true;
    }

    bool set_replicating(U::UObject* actor)
    {
        const auto replicated = engine::flag(actor, STR("bReplicates"));
        const auto movement = engine::flag(actor, STR("bReplicateMovement"));
        if (!replicated || !movement) return false;
        auto* frequency = engine::member<U::FFloatProperty>(actor, STR("NetUpdateFrequency"));
        if (!frequency) return false;
        if (frequency->GetPropertyValueInContainer(actor) > 20.f)
            frequency->SetPropertyValueInContainer(actor, 20.f);
        if ((!*replicated && !set_bool(actor, STR("/Script/Engine.Actor:SetReplicates"), STR("bInReplicates"), true)) ||
            (!*movement && !set_bool(actor, STR("/Script/Engine.Actor:SetReplicateMovement"), STR("bInReplicateMovement"), true)))
            return false;
        return engine::flag(actor, STR("bReplicates")) == true && engine::flag(actor, STR("bReplicateMovement")) == true &&
            engine::invoke_empty(actor, STR("/Script/Engine.Actor:ForceNetUpdate"));
    }

    bool marker(U::UObject* actor)
    {
        return engine::live(actor) && visit.marker_type.Get() && actor->GetClassPrivate() == visit.marker_type.Get() &&
            !actor->HasAnyFlags(U::RF_WasLoaded);
    }

    unsigned number(U::AActor* marker)
    {
        const double offset = marker->K2_GetActorLocation().GetZ() - marker_height;
        if (!std::isfinite(offset)) return 0;
        const auto rounded = std::round(offset);
        return rounded >= 1. && rounded <= maximum_number && std::abs(offset - rounded) < .25
            ? static_cast<unsigned>(rounded) : 0;
    }

    std::optional<unsigned> parse_number(std::string_view value, std::string_view map)
    {
        if (!value.starts_with(prefix)) return {};
        value.remove_prefix(prefix.size());
        const auto delimiter = value.find('#');
        if (delimiter == value.npos || value.substr(0, delimiter) != map) return {};
        value.remove_prefix(delimiter + 1);
        if (value.empty() || value.size() > 5 || value.front() == '0') return {};
        unsigned id{};
        const auto* end = value.data() + value.size();
        const auto converted = std::from_chars(value.data(), end, id);
        if (converted.ec != std::errc{} || converted.ptr != end || !id || id > maximum_number) return {};
        return id;
    }

    void enqueue(U::AActor* actor)
    {
        if (!U::IsInGameThreadRaw() || visit.map.empty() || !engine::live(actor) ||
            visit.references.contains(actor) || visit.pending.size() >= capacity) return;
        if (is_host() ? !visit.base.Get() || !actor->IsA(static_cast<U::UClass*>(visit.base.Get())) : !marker(actor))
            return;
        if (is_host() ? !body_in_level(actor, world(), false) : actor->GetWorld() != world()) return;
        if (std::ranges::any_of(visit.pending, [actor](const auto& row) { return row.actor.Get() == actor; })) return;
        const auto now = Clock::now();
        visit.pending.push_back({actor, now, now + registration_lifetime});
    }

    void forget(U::AActor* actor, U::EEndPlayReason reason)
    {
        if (!U::IsInGameThreadRaw() || !actor || visit.map.empty()) return;
        auto location = visit.references.find(actor);
        if (location == visit.references.end()) return;
        auto* referenced = actor;
        const auto entry = visit.entries.find(location->second);
        if (entry != visit.entries.end())
        {
            if (auto* body = entry->second.actor.GetEvenIfUnreachable()) referenced = static_cast<U::AActor*>(body);
            if (auto* identity = entry->second.marker.GetEvenIfUnreachable())
            {
                visit.references.erase(identity);
                if (identity != actor && is_host() && reason != U::EEndPlayReason::LevelTransition &&
                    visit.dead_markers.size() < capacity)
                    visit.dead_markers.emplace_back(identity);
            }
            visit.entries.erase(entry);
        }
        visit.references.erase(referenced);
        visit.references.erase(actor);
    }

    void install()
    {
        if (hooks[0] != Hook::ERROR_ID) return;
        constexpr auto owner = STR("SilverfishCoopNative");
        hooks[0] = Hook::RegisterBeginPlayPostCallback(
            [](Iteration&, U::AActor* actor) { enqueue(actor); },
            {false, false, owner, STR("Record stock critter births after BeginPlay")});
        hooks[1] = Hook::RegisterProcessEventPreCallback(
            [](Iteration&, U::UObject* actor, U::UFunction* function, void*)
            {
                static const U::FName owner_changed{STR("OnRep_Owner"), U::FNAME_Find};
                if (!U::IsInGameThreadRaw() || is_host() || visit.map.empty() || !function ||
                    function->GetFName() != owner_changed || !marker(actor) ||
                    function != engine::find<U::UFunction>(STR("/Script/Engine.Actor:OnRep_Owner"))) return;
                enqueue(static_cast<U::AActor*>(actor));
            }, {false, false, owner, STR("Qualify a replicated critter owner reference")});
        hooks[2] = Hook::RegisterEndPlayPreCallback(
            [](Iteration&, U::AActor* actor, U::EEndPlayReason reason) { forget(actor, reason); },
            {false, false, owner, STR("Retire stock critter references with their actors")});
        if (std::ranges::find(hooks, Hook::ERROR_ID) != hooks.end()) critter::uninstall_hooks();
    }

    bool census(U::UWorld* expected, U::UClass* type)
    {
        auto* statics = engine::find(statics_class);
        engine::Call call{statics, STR("/Script/Engine.GameplayStatics:GetAllActorsOfClass"), 3, 0x20, true};
        auto* selected = call.param<U::FClassProperty>(STR("ActorClass"), 8, sizeof(void*));
        auto* result = call.param<U::FArrayProperty>(STR("OutActors"), 0x10, 16);
        auto* actor = engine::find<U::UClass>(actor_class);
        auto* inner = result ? U::CastField<U::FObjectProperty>(result->GetInner()) : nullptr;
        if (!actor || !type || !type->IsChildOf(actor) ||
            !call.object(STR("WorldContextObject"), 0, STR("/Script/CoreUObject.Object")) ||
            !selected || selected->GetMetaClass().Get() != actor || !result ||
            !result->HasAnyPropertyFlags(U::CPF_OutParm) || !inner || inner->GetPropertyClass().Get() != actor) return false;
        call.copy_at(0, expected);
        call.copy_at(8, type);
        result->InitializeValue_InContainer(call.data.data());
        call.invoke(statics);
        {
            U::FScriptArrayHelper values(result, result->ContainerPtrToValuePtr<void>(call.data.data()));
            if (values.Num() > 0 && values.Num() <= 8192)
                for (int i = 0; i < values.Num() && visit.pending.size() < capacity; ++i)
                    if (auto* entry = U::Cast<U::AActor>(inner->GetObjectPropertyValue(values.GetRawPtr(i)))) enqueue(entry);
        }
        result->DestroyValue_InContainer(call.data.data());
        return true;
    }

    void destroy_marker(U::UObject* actor, U::UWorld* expected)
    {
        if (marker(actor) && engine::live_actor(actor, expected) && role(actor) == 3)
            static_cast<U::AActor*>(actor)->K2_DestroyActor();
    }

    bool enroll(U::AActor* candidate, U::UWorld* expected)
    {
        if (visit.references.contains(candidate) || visit.entries.size() >= capacity) return true;
        auto* actor = candidate;
        U::AActor* identity{};
        unsigned id{};
        if (!is_host())
        {
            if (!marker(candidate) || role(candidate) == 3) return true;
            id = number(candidate);
            identity = candidate;
            actor = U::Cast<U::AActor>(engine::object_field(identity, STR("Owner")));
            if (!id && actor && !stock_recipe(actor)) return true;
            if (!id || role(candidate) != 1 || !actor || role(actor) != 1) return false;
        }
        const auto* recipe = stock_recipe(actor);
        if (!recipe) return true;
        if (!collectible(actor, expected, is_host() ? 3 : 1)) return false;
        if (is_host())
        {
            if (serial >= maximum_number || !set_replicating(actor)) return true;
            id = ++serial;
            const U::FWeakObjectPtr source{actor};
            identity = silverfish::native_stock_actor_reference::spawn(expected, actor, marker_height + id);
            if (!identity) return false;
            if (source.Get() != actor || !silverfish::native_stock_actor_reference::publish(identity))
            {
                destroy_marker(identity, expected);
                return true;
            }
        }
        if (visit.entries.contains(id) || visit.references.contains(actor)) return true;
        visit.entries.emplace(id, Binding{actor, identity, recipe});
        visit.references.emplace(actor, id);
        visit.references.emplace(identity, id);
        if (!is_host()) visit.movement.push_back(id);
        return true;
    }

    bool visible(U::UObject* actor, bool hidden, bool collision)
    {
        return engine::flag(actor, STR("bHidden")) == hidden &&
            engine::flag(actor, STR("bActorEnableCollision")) == collision;
    }

    bool set_visible(U::UObject* actor, bool hidden, bool collision)
    {
        return set_bool(actor, STR("/Script/Engine.Actor:SetActorHiddenInGame"), STR("bNewHidden"), hidden) &&
            set_bool(actor, STR("/Script/Engine.Actor:SetActorEnableCollision"), STR("bNewActorEnableCollision"), collision) &&
            visible(actor, hidden, collision);
    }

    bool live_binding(const Binding& binding, U::UWorld* expected)
    {
        auto* body = U::Cast<U::AActor>(binding.actor.Get());
        auto* identity = binding.marker.Get();
        return marker(identity) && engine::live_actor(identity, expected) &&
            engine::object_field(identity, STR("Owner")) == body &&
            collectible(body, expected, is_host() ? 3 : 1);
    }

    void present_movement(U::UObject* actor)
    {
        auto* mesh = engine::object_field(actor, STR("StaticMesh"));
        auto* movement = engine::object_field(actor, STR("CharacterMovement"));
        if (!engine::exact(mesh, STR("/Script/Engine.StaticMeshComponent")) || engine::owner(mesh) != actor ||
            !engine::exact(movement, STR("/Script/Engine.CharacterMovementComponent")) || engine::owner(movement) != actor)
            return;
        auto* method = movement->GetClassPrivate()->GetFunctionByNameInChain(U::FName{STR("IsFalling"), U::FNAME_Find});
        if (!method) return;
        const auto answer = engine::read_bool(movement, method->GetPathName().c_str());
        if (!answer) return;
        auto* desired = engine::object_field(actor, *answer ? STR("Mesh_Hopping") : STR("Mesh_Normal"));
        if (!engine::exact(desired, STR("/Script/Engine.StaticMesh")) || engine::object_field(mesh, STR("StaticMesh")) == desired)
            return;
        engine::Call call{mesh, STR("/Script/Engine.StaticMeshComponent:SetStaticMesh"), 2, 9};
        if (!call.object(STR("NewMesh"), 0, STR("/Script/Engine.StaticMesh")) ||
            !call.param<U::FBoolProperty>(STR("ReturnValue"), 8, 1, true)) return;
        call.copy_at(0, desired);
        call.invoke(mesh);
    }
}

void critter::observe(const observation::Snapshot& snapshot, observation::Seat seat)
{
    if (!U::IsInGameThreadRaw()) return;
    if (snapshot.pawns.empty() || !snapshot.world || !snapshot.driver || !snapshot.controller || snapshot.map.empty() ||
        (seat == observation::Seat::host) != (snapshot.server_connection == nullptr) ||
        snapshot.pawns.front().controller != snapshot.controller)
    {
        clear();
        return;
    }
    auto* local = snapshot.pawns.front().actor;
    if (world() != snapshot.world || visit.driver.Get() != snapshot.driver || visit.server.Get() != snapshot.server_connection ||
        visit.local.Get() != local || visit.controller.Get() != snapshot.controller || visit.map != snapshot.map || visit.seat != seat)
    {
        clear();
        visit.world = snapshot.world;
        visit.driver = snapshot.driver;
        visit.server = snapshot.server_connection;
        visit.local = local;
        visit.controller = snapshot.controller;
        visit.map = snapshot.map;
        visit.seat = seat;
    }
    if (!current(snapshot.world))
    {
        clear();
        return;
    }
    if (serial_world.Get() != snapshot.world)
    {
        serial_world = snapshot.world;
        serial = 0;
    }
    const auto now = Clock::now();
    if (now < visit.next_update) return;
    visit.next_update = now + refresh_interval;
    if (!visit.base.Get() || !visit.marker_type.Get())
    {
        visit.base = engine::find<U::UClass>(critter_class);
        visit.marker_type = engine::find<U::UClass>(marker_class);
        if (!visit.base.Get() || !visit.marker_type.Get()) return;
    }
    if (hooks[0] == Hook::ERROR_ID) install();
    if (hooks[0] == Hook::ERROR_ID) return;
    if (!visit.censused)
    {
        auto* type = U::Cast<U::UClass>((is_host() ? visit.base : visit.marker_type).Get());
        visit.censused = census(snapshot.world, type);
    }
    for (std::size_t i = 0, limit = std::min<std::size_t>(visit.pending.size(), 16); i < limit; ++i)
    {
        auto pending = visit.pending.front();
        visit.pending.pop_front();
        auto* actor = U::Cast<U::AActor>(pending.actor.Get());
        if (now >= pending.expires ||
            (is_host() ? !body_in_level(actor, snapshot.world, false) : !engine::live_actor(actor, snapshot.world))) continue;
        if (now >= pending.retry)
        {
            if (enroll(actor, snapshot.world)) continue;
            pending.retry = now + retry_interval;
        }
        visit.pending.push_back(pending);
    }
    for (std::size_t i = 0; i < 16 && !visit.dead_markers.empty(); ++i)
    {
        const auto old = visit.dead_markers.front();
        visit.dead_markers.pop_front();
        destroy_marker(old.Get(), snapshot.world);
    }
    for (std::size_t i = 0, limit = std::min<std::size_t>(visit.movement.size(), 32); i < limit; ++i)
    {
        const auto id = visit.movement.front();
        visit.movement.pop_front();
        if (const auto view = visit.entries.find(id); view != visit.entries.end())
        {
            if (!view->second.claimed && live_binding(view->second, snapshot.world))
                present_movement(view->second.actor.Get());
            visit.movement.push_back(id);
        }
    }
}

void critter::clear()
{
    if (!U::IsInGameThreadRaw() || visit.map.empty()) return;
    if (is_host() && current(world()))
    {
        std::vector<U::FWeakObjectPtr> markers;
        for (const auto& pair : visit.entries) markers.push_back(pair.second.marker);
        for (const auto& weak : visit.dead_markers) markers.push_back(weak);
        for (const auto& weak : markers) destroy_marker(weak.Get(), world());
    }
    visit = {};
}

void critter::uninstall_hooks()
{
    clear();
    for (auto& hook : hooks)
    {
        if (hook != Hook::ERROR_ID) Hook::UnregisterCallback(hook);
        hook = Hook::ERROR_ID;
    }
}

bool critter::stock_interaction(U::UObject* actor, U::UFunction* function)
{
    return function && stock_recipe(actor, function);
}

std::optional<critter::Pickup> critter::focused(U::UWorld* expected, U::UObject* component)
{
    if (!current(expected)) return {};
    auto* actor = engine::owner(component);
    if (!actor || (component != engine::object_field(actor, STR("CapsuleComponent")) &&
        component != engine::object_field(actor, STR("StaticMesh")))) return {};
    const auto reference = visit.references.find(actor);
    if (reference == visit.references.end()) return {};
    const auto bound = visit.entries.find(reference->second);
    if (bound == visit.entries.end() || bound->second.actor.Get() != actor || bound->second.claimed ||
        !live_binding(bound->second, expected) || !visible(actor, false, true)) return {};
    return Pickup{actor, std::string{prefix} + visit.map + '#' + std::to_string(bound->first), bound->second.recipe->wire_item};
}

bool critter::source(std::string_view occurrence) { return occurrence.starts_with(prefix); }

silverfish::loot_escrow::ClaimResult critter::claim(U::UWorld* expected, U::UObject* pawn, U::UObject* save,
    U::UObject* canonical, std::string_view occurrence, std::string_view item, Grant grant)
{
    const auto id = parse_number(occurrence, visit.map);
    if (!id || !grant || !is_host() || !current(expected) || !engine::live_actor(pawn, expected))
        return {false, "native_critter_scope_unavailable"};
    const auto found = visit.entries.find(*id);
    if (found == visit.entries.end() || found->second.claimed)
        return {false, "native_placed_pickup_already_claimed"};
    auto* actor = U::Cast<U::AActor>(found->second.actor.Get());
    if (!live_binding(found->second, expected) || !visible(actor, false, true) || found->second.recipe->wire_item != item)
        return {false, "native_critter_source_unavailable"};
    auto* type = engine::find<U::UClass>(found->second.recipe->cargo);
    auto* base = engine::find<U::UClass>(stock_item_class);
    if (!type || !base || type == base || !type->IsChildOf(base))
        return {false, "native_critter_item_unavailable"};
    const U::FWeakObjectPtr original{actor}, identity{found->second.marker};
    const auto same_source = [&] {
        const auto row = visit.entries.find(*id);
        return original.Get() == actor && current(expected) && row != visit.entries.end() &&
            row->second.actor.Get() == actor && row->second.marker.Get() == identity.Get() && live_binding(row->second, expected);
    };
    bool changed = false;
    const loot_escrow::PlacedSourceChange change{
        .apply = [&] {
            if (!same_source() || !visible(actor, false, true)) return false;
            changed = true;
            return set_visible(actor, true, false);
        },
        .settled = [&] { return same_source() && visible(actor, true, false); },
        .restore = [&] { return !changed || (same_source() && set_visible(actor, false, true)); },
    };
    auto result = grant(expected, pawn, save, canonical, type, change);
    if (result.accepted)
    {
        if (auto committed = visit.entries.find(*id); committed != visit.entries.end() && committed->second.actor.Get() == actor)
            committed->second.claimed = true;
        if (original.Get() == actor && current(expected) && body_in_level(actor, expected, false))
            actor->K2_DestroyActor();
    }
    return result;
}

bool critter::retire(U::UWorld* expected, std::string_view occurrence, std::string_view item)
{
    const auto id = parse_number(occurrence, visit.map);
    if (!id || is_host() || !current(expected) ||
        std::ranges::find(recipes, item, &Recipe::wire_item) == recipes.end()) return false;
    const auto found = visit.entries.find(*id);
    if (found == visit.entries.end()) return true; // The host's actor removal may already have arrived.
    if (found->second.recipe->wire_item != item) return false;
    if (auto* actor = U::Cast<U::AActor>(found->second.actor.Get());
        body_in_level(actor, expected, false) && role(actor) == 1)
    {
        if (!set_visible(actor, true, false)) return false;
        found->second.claimed = true;
    }
    return true;
}

bool critter::restore(U::UWorld* expected, std::string_view occurrence, std::string_view item)
{
    // Critters never use the placed-loot preview. Stock movement stays visible
    // until the host settles the claim and destroys the authoritative actor.
    return !is_host() && current(expected) && parse_number(occurrence, visit.map) &&
        std::ranges::find(recipes, item, &Recipe::wire_item) != recipes.end();
}

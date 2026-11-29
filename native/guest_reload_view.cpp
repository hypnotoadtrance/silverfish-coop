#include "guest_reload_view.hpp"

#include "guest_item.hpp"
#include "guest_join.hpp"
#include "guest_primary_input.hpp"
#include "title_startup.hpp"

#include <Unreal/AActor.hpp>
#include <Unreal/CoreUObject/UObject/Class.hpp>
#include <Unreal/CoreUObject/UObject/UnrealType.hpp>
#include <Unreal/FURL.hpp>
#include <Unreal/FWeakObjectPtr.hpp>
#include <Unreal/FWorldContext.hpp>
#include <Unreal/Hooks/Hooks.hpp>
#include <Unreal/Property/FEnumProperty.hpp>
#include <Unreal/UObjectHashTables.hpp>
#include <Unreal/UnrealInitializer.hpp>
#include <Unreal/World.hpp>

#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <optional>

namespace reload_view = silverfish::native_guest_reload_view;

namespace
{
    namespace U = RC::Unreal;
    namespace H = U::Hook;
    namespace items = silverfish::native_guest_item;
    using Clock = std::chrono::steady_clock;
    using Byte = std::uint8_t;

    constexpr auto module = STR("SilverfishCoopNative");
    constexpr auto rig_path = STR("/Script/Engine.SkeletalMeshComponent");
    constexpr auto sequence_path = STR("/Script/Engine.AnimSequence");
    constexpr auto weapon_path = STR("/Game/Classes/Weapons/Weapon_Master_BP.Weapon_Master_BP_C");
    constexpr auto always_tick_pose_and_refresh = Byte{0};

    struct Playback
    {
        U::FWeakObjectPtr world, pawn, receiver, weapon, rig, playing;
        Clock::time_point ends;
        Byte previous_tick{};
    } playback;

    H::GlobalCallbackId tick_hook = H::ERROR_ID, travel_hook = H::ERROR_ID;

    template <typename T>
    T* find(const U::TCHAR* path)
    {
        return U::Cast<T>(U::FUObjectHashTables::StaticFindObjectByPath(nullptr, path, false, true));
    }

    bool live(U::UObject* object)
    {
        constexpr auto excluded = static_cast<U::EObjectFlags>(
            U::RF_ClassDefaultObject | U::RF_ArchetypeObject | U::RF_BeginDestroyed | U::RF_FinishDestroyed);
        return object && !object->IsUnreachable() && !object->HasAnyFlags(excluded);
    }

    bool is_a(U::UObject* object, const U::TCHAR* path)
    {
        auto* type = find<U::UClass>(path);
        return type && live(object) && object->IsA(type);
    }

    template <typename T>
    T* field(U::UStruct* owner, const U::TCHAR* name)
    {
        auto* value = owner ? U::CastField<T>(owner->GetPropertyByNameInChain(name)) : nullptr;
        return value && value->GetArrayDim() == 1 ? value : nullptr;
    }

    template <typename T>
    T* field(U::UObject* owner, const U::TCHAR* name)
    {
        return live(owner) ? field<T>(owner->GetClassPrivate(), name) : nullptr;
    }

    U::UObject* object(U::UObject* owner, const U::TCHAR* name)
    {
        auto* value = field<U::FObjectProperty>(owner, name);
        return value ? value->GetObjectPropertyValue(value->ContainerPtrToValuePtr<void>(owner)) : nullptr;
    }

    std::optional<bool> boolean(U::UObject* owner, const U::TCHAR* name)
    {
        auto* value = field<U::FBoolProperty>(owner, name);
        return value ? std::optional{value->GetPropertyValueInContainer(owner)} : std::nullopt;
    }

    U::UFunction* function(U::UObject* owner, const U::TCHAR* path, int count, int size, bool native = true)
    {
        auto* candidate = find<U::UFunction>(path);
        auto* type = candidate ? U::Cast<U::UClass>(candidate->GetOuterPrivate()) : nullptr;
        return live(owner) && live(candidate) && type && owner->IsA(type) &&
            candidate->HasAnyFunctionFlags(U::FUNC_Native) == native &&
            !candidate->HasAnyFunctionFlags(U::FUNC_Net | U::FUNC_Static) &&
            candidate->GetNumParms() == count && candidate->GetParmsSize() == size ? candidate : nullptr;
    }

    template <typename T>
    T* param(U::UFunction* call, const U::TCHAR* name, int offset, int size, bool result = false)
    {
        auto* value = field<T>(static_cast<U::UStruct*>(call), name);
        return value && value->GetOffset_Internal() == offset && value->GetSize() == size &&
            value->HasAnyPropertyFlags(U::CPF_Parm) && value->HasAnyPropertyFlags(U::CPF_ReturnParm) == result &&
            (!result || call->GetReturnProperty() == value) ? value : nullptr;
    }

    bool actor_here(U::UObject* actor, U::UWorld* world)
    {
        return is_a(actor, STR("/Script/Engine.Actor")) &&
            static_cast<U::AActor*>(actor)->GetWorld() == world && boolean(actor, STR("bActorIsBeingDestroyed")) == false;
    }

    bool owned_weapon(U::UObject* weapon, U::AActor* pawn, U::UWorld* world)
    {
        return is_a(weapon, weapon_path) && actor_here(weapon, world) &&
            object(weapon, STR("User")) == pawn && object(weapon, STR("Player_Ref")) == pawn;
    }

    U::FEnumProperty* tick_option(U::UObject* rig)
    {
        auto* option = field<U::FEnumProperty>(rig, STR("VisibilityBasedAnimTickOption"));
        return option && option->GetSize() == 1 &&
            option->GetEnum().Get() == find<U::UEnum>(STR("/Script/Engine.EVisibilityBasedAnimTickOption")) &&
            U::CastField<U::FByteProperty>(option->GetUnderlyingProperty()) ? option : nullptr;
    }

    Byte& tick_value(U::FEnumProperty* option, U::UObject* rig)
    {
        return *option->ContainerPtrToValuePtr<Byte>(rig);
    }

    bool rig_matches(U::UObject* weapon, U::UObject* rig)
    {
        return is_a(rig, rig_path) && rig->GetOuterPrivate() == weapon && object(weapon, STR("Wep_Skeli")) == rig;
    }

    bool is_playing(U::UObject* rig, U::UFunction* call)
    {
        auto* result = param<U::FBoolProperty>(call, STR("ReturnValue"), 0, sizeof(Byte), true);
        if (!result) return false;
        Byte playing{};
        rig->ProcessEvent(call, &playing);
        return result->GetPropertyValueInContainer(&playing);
    }

    void restore(U::UWorld* world)
    {
        if (!world || playback.world.Get() != world) return;
        const auto prior = playback;
        playback = {};
        auto* weapon = prior.weapon.Get();
        auto* rig = prior.rig.Get();
        if (actor_here(weapon, world) && rig_matches(weapon, rig))
        {
            if (auto* option = tick_option(rig); option && tick_value(option, rig) == always_tick_pose_and_refresh)
                tick_value(option, rig) = prior.previous_tick;
        }
    }

    void update(U::UEngine* engine)
    {
        auto* source = static_cast<U::UWorld*>(playback.world.Get());
        if (!source) return;
        auto* world = silverfish::native_title_startup::command_world(engine);
        if (!world) return;
        if (source != world)
        {
            playback = {};
            return;
        }
        auto* pawn = playback.pawn.Get();
        auto* weapon = playback.weapon.Get();
        auto* rig = playback.rig.Get();
        if (Clock::now() >= playback.ends || !actor_here(pawn, world) ||
            boolean(pawn, STR("Dead")) != false || object(pawn, STR("EquipedItem")) != playback.receiver.Get() ||
            !actor_here(weapon, world) || !rig_matches(weapon, rig) ||
            !is_playing(rig, U::Cast<U::UFunction>(playback.playing.Get())))
            restore(world);
    }
}

std::string reload_view::play(U::UWorld* world, std::string_view visit, std::string_view map,
    std::string_view pawn_name, std::string_view guid, int previous_ammo, bool underbarrel)
{
    if (!U::IsInGameThreadRaw() || !U::UnrealInitializer::ShouldUseHashTables() || !world ||
        tick_hook == H::ERROR_ID || travel_hook == H::ERROR_ID || guid.size() != 32 || previous_ammo < 0) return {};
    try
    {
        const auto local = silverfish::native_guest_join::clock_seat(world, visit, map);
        auto* pawn = local ? local->pawn : nullptr;
        if (!actor_here(pawn, world) || boolean(pawn, STR("Dead")) != false ||
            RC::to_utf8_string(pawn->GetFullName()) != pawn_name) return {};
        auto* receiver = object(pawn, STR("EquipedItem"));
        if (!owned_weapon(receiver, pawn, world) || items::local_equipped_identity(pawn, receiver) != guid) return {};
        auto* weapon = underbarrel ? items::active_loki_barrel(pawn, receiver) : receiver;
        if (!owned_weapon(weapon, pawn, world)) return {};
        auto* capacity = field<U::FIntProperty>(weapon, STR("MagSize"));
        const int maximum = capacity ? capacity->GetPropertyValueInContainer(weapon) : 0;
        const auto single_reload = boolean(weapon, STR("SingleReload"));
        if (!single_reload || maximum > 4096 || previous_ammo >= maximum) return {};

        auto* rig = object(weapon, STR("Wep_Skeli"));
        auto* clip = object(weapon, previous_ammo > 0 && !*single_reload ? STR("Reload_Wet_Anim") : STR("Reload_Dry_Anim"));
        if (!rig_matches(weapon, rig) || !is_a(clip, sequence_path)) return {};
        auto* mesh = object(rig, STR("SkinnedAsset"));
        auto* skeleton = object(clip, STR("Skeleton"));
        if (!is_a(mesh, STR("/Script/Engine.SkeletalMesh")) || !is_a(skeleton, STR("/Script/Engine.Skeleton")) ||
            object(mesh, STR("Skeleton")) != skeleton) return {};

        auto* length_method = function(clip, STR("/Script/Engine.AnimationAsset:GetPlayLength"), 1, sizeof(float));
        auto* playing = function(rig, STR("/Script/Engine.SkeletalMeshComponent:IsPlaying"), 1, sizeof(Byte));
        auto* animation = function(rig, STR("/Script/Engine.SkeletalMeshComponent:PlayAnimation"), 2, sizeof(void*) + sizeof(Byte));
        auto* motion = param<U::FObjectProperty>(animation, STR("NewAnimToPlay"), 0, sizeof(void*));
        auto* looping = param<U::FBoolProperty>(animation, STR("bLooping"), 8, sizeof(Byte));
        auto* length_value = param<U::FFloatProperty>(length_method, STR("ReturnValue"), 0, sizeof(float), true);
        auto* option = tick_option(rig);
        if (!length_value || !param<U::FBoolProperty>(playing, STR("ReturnValue"), 0, sizeof(Byte), true) ||
            !motion || motion->GetPropertyClass().Get() != find<U::UClass>(STR("/Script/Engine.AnimationAsset")) ||
            !looping || animation->GetReturnProperty() || !option) return {};
        float length{};
        clip->ProcessEvent(length_method, &length);
        if (!std::isfinite(length) || length <= 0.0f || length > 5.0f) return {};

        auto path = RC::to_utf8_string(clip->GetPathName());
        restore(world);
        if (boolean(weapon, STR("Reload_CancelsScope")) == true && boolean(pawn, STR("Aiming")) == true)
        {
            auto* cancel = function(pawn, STR("/Game/Classes/Player/Player_FP.Player_FP_C:CancelScope"), 0, 0, false);
            if (!cancel || cancel->GetReturnProperty()) return {};
            const U::FWeakObjectPtr pawn_ref{pawn}, receiver_ref{receiver}, weapon_ref{weapon}, rig_ref{rig}, clip_ref{clip};
            pawn->ProcessEvent(cancel, nullptr);
            if (pawn_ref.Get() != pawn || receiver_ref.Get() != receiver || weapon_ref.Get() != weapon ||
                rig_ref.Get() != rig || clip_ref.Get() != clip || !actor_here(pawn, world) ||
                object(pawn, STR("EquipedItem")) != receiver || !owned_weapon(weapon, pawn, world) ||
                !rig_matches(weapon, rig)) return {};
        }

        playback = {world, pawn, receiver, weapon, rig, playing,
            Clock::now() + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<float>{length}),
            tick_value(option, rig)};
        tick_value(option, rig) = always_tick_pose_and_refresh;
        struct Args { U::UObject* clip; Byte looping{}; } args{clip};
        static_assert(offsetof(Args, looping) == 8);
        // The engine drives the stock clip and its authored animation notifies.
        rig->ProcessEvent(animation, &args);
        if (playback.rig.Get() == rig && live(rig) && is_playing(rig, playing))
        {
            silverfish::native_guest_primary_input::observe_weapon_cycle(rig, clip);
            return path;
        }
    }
    catch (const std::exception&) {}
    restore(world);
    return {};
}

void reload_view::install_hooks()
{
    if (travel_hook != H::ERROR_ID || tick_hook != H::ERROR_ID) return;
    travel_hook = H::RegisterLoadMapPreCallback(
        [](auto& call, U::UEngine*, U::FWorldContext& context, U::FURL, U::UPendingNetGame*, U::FString&) {
            if (!U::IsInGameThreadRaw() || call.OriginalFunctionCallPrevented()) return;
            try { restore(context.GetThisCurrentWorld().Get()); }
            catch (const std::exception&) {}
        }, {false, true, module, STR("Restore the guest weapon rig before stock travel")});
    if (travel_hook == H::ERROR_ID) return;
    tick_hook = H::RegisterEngineTickPostCallback(
        [](auto&, U::UEngine* engine, float, bool idle) {
            if (idle || !U::IsInGameThreadRaw() || !playback.world.Get()) return;
            try { update(engine); }
            catch (const std::exception&) {}
        }, {false, true, module, STR("Restore the guest weapon rig after its stock reload")});
    if (tick_hook == H::ERROR_ID)
    {
        H::UnregisterCallback(travel_hook);
        travel_hook = H::ERROR_ID;
    }
}

void reload_view::uninstall_hooks()
{
    if (tick_hook != H::ERROR_ID) H::UnregisterCallback(tick_hook);
    if (travel_hook != H::ERROR_ID) H::UnregisterCallback(travel_hook);
    tick_hook = travel_hook = H::ERROR_ID;
    if (U::IsInGameThreadRaw()) restore(static_cast<U::UWorld*>(playback.world.Get()));
    playback = {};
}

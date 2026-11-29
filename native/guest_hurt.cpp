#include "guest_hurt.hpp"

#include "guest_health.hpp"
#include "native_death.hpp"
#include "player_callouts.hpp"
#include "weather_reflection.hpp"

#include <Unreal/FFrame.hpp>
#include <Unreal/FWeakObjectPtr.hpp>
#include <Unreal/Hooks.hpp>
#include <Unreal/UnrealInitializer.hpp>
#include <Unreal/World.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <deque>
#include <format>
#include <optional>

namespace
{
    namespace U = RC::Unreal;
    namespace H = U::Hook;
    namespace stock = silverfish::weather_reflection;
    namespace hurt = silverfish::native_guest_hurt;
    namespace death = silverfish::native_death;
    using Iteration = H::TCallbackIterationData<void>;
    using Clock = std::chrono::steady_clock;
    using Point = std::array<double, 3>;
    using stock::exact;
    using stock::field;
    using stock::find;
    using stock::flag;
    using stock::live;
    using stock::member;
    using stock::object_field;

    constexpr auto player_class = STR("/Game/Classes/Player/Player_FP.Player_FP_C");
    constexpr auto damage_class = STR("/Game/Classes/Player/PlayerAssets/PPActor_Damage_BP.PPActor_Damage_BP_C");
    constexpr auto damage_type = STR("/Game/Classes/Libraries/Structs/Damage_Struct.Damage_Struct");
    constexpr auto vector_type = STR("/Script/CoreUObject.Vector");
    constexpr auto hit_type = STR("/Script/Engine.HitResult");
    constexpr auto sound_type = STR("/Script/Engine.SoundBase");
    constexpr auto serial_limit = std::uint64_t{1} << 53;
    constexpr auto cue_lifetime = std::chrono::seconds{2};
    constexpr std::size_t cue_limit = 12;

    struct DamageChannel { unsigned bit; const U::TCHAR* name; };
    constexpr std::array channels{
        DamageChannel{1, STR("Kenetic_2_47ECE93447043FC41017B8B98F2C7DE5")},
        DamageChannel{1, STR("ArmorPenitration_4_E48DD35840D3699D8F37E48678EF29E4")},
        DamageChannel{1, STR("Stabbing_8_64710D2D4AB4232B4DD604AC3CD0219C")},
        DamageChannel{1, STR("Slashing_10_58FFFE444BD41CE5D15EAA80BC0D9DF1")},
        DamageChannel{2, STR("BluntForce_6_6923B3964740DE281BD773BCCAAC2772")},
        DamageChannel{4, STR("Fire_12_2B415A724C533C075B6BB390B76BF247")},
        DamageChannel{4, STR("Acid_20_F4C551B34F620FDF72D2F2A64DE15F3E")},
        DamageChannel{8, STR("Poison_14_68E96E324AD705A7F95362BBC781E220")},
    };

    struct TimedCue { hurt::Cue cue; Clock::time_point created; };
    struct Victim
    {
        U::FWeakObjectPtr world, pawn, save;
        std::uint64_t visit{};
        std::optional<std::array<double, 2>> vitals;
        std::deque<TimedCue> cues;
    };
    std::array<Victim, 4> victims;
    std::uint64_t next_serial{};
    struct Playback
    {
        U::FWeakObjectPtr pawn, save, world;
        std::string session, visit;
        std::uint64_t serial{};
    } playback;
    std::array<H::GlobalCallbackId, 3> hooks{H::ERROR_ID, H::ERROR_ID, H::ERROR_ID};

    template<class Property>
    Property* param(U::UFunction* function, const U::TCHAR* name, int offset, int size)
    {
        auto* value = field<Property>(function, name);
        return value && value->HasAnyPropertyFlags(U::CPF_Parm) && !value->HasAnyPropertyFlags(U::CPF_ReturnParm) &&
            value->GetOffset_Internal() == offset && value->GetSize() == size ? value : nullptr;
    }

    U::FStructProperty* structure(U::UFunction* function, const U::TCHAR* name, int offset, int size, const U::TCHAR* type)
    {
        auto* value = param<U::FStructProperty>(function, name, offset, size);
        auto* expected = find<U::UScriptStruct>(type);
        return value && expected && value->GetStruct().Get() == expected ? value : nullptr;
    }

    bool script(U::UFunction* function, const U::TCHAR* owner, int parameters, int size)
    {
        return live(function) && function->GetOuterPrivate() == find<U::UClass>(owner) &&
            !function->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) && !function->GetReturnProperty() &&
            function->GetNumParms() == parameters && function->GetParmsSize() == size;
    }

    std::optional<std::array<double, 2>> vitals(U::UObject* save)
    {
        auto* health = member<U::FDoubleProperty>(save, STR("PlayerHealth"));
        auto* regen = member<U::FDoubleProperty>(save, STR("PlayerRegen"));
        if (!health || !regen) return {};
        const auto values = std::array{health->GetPropertyValueInContainer(save), regen->GetPropertyValueInContainer(save)};
        return std::ranges::all_of(values, [](double value) { return std::isfinite(value) && std::abs(value) <= 1e6; })
            ? std::optional{values} : std::nullopt;
    }

    bool bounded(Point direction)
    {
        return std::ranges::all_of(direction, [](double axis) { return std::isfinite(axis) && std::abs(axis) <= 1e9; });
    }

    unsigned sound_mask(U::UScriptStruct* type, const void* data)
    {
        unsigned mask{};
        for (const auto& channel : channels)
            if (auto* value = field<U::FDoubleProperty>(type, channel.name))
            {
                const auto amount = value->GetPropertyValueInContainer(data);
                if (std::isfinite(amount) && amount > 3. && amount <= 1e6) mask |= channel.bit;
            }
        return mask;
    }

    void record(U::UWorld* world, U::UObject* pawn, const death::ResidentHurtTarget& target,
        double amount, Point direction, unsigned mask)
    {
        if (!std::isfinite(amount) || amount < 1. || !bounded(direction) || next_serial + 1 >= serial_limit) return;
        const auto current = vitals(target.save);
        if (!current) return;
        auto found = std::ranges::find_if(victims, [&](const Victim& row) { return row.pawn.Get() == pawn; });
        if (found == victims.end())
            found = std::ranges::find_if(victims, [&](const Victim& row) {
                return !row.pawn.Get() || row.world.Get() != world || row.visit != target.visit || row.cues.empty();
            });
        if (found == victims.end()) return;
        auto& row = *found;
        if (row.pawn.Get() != pawn || row.save.Get() != target.save || row.world.Get() != world || row.visit != target.visit)
            row = {world, pawn, target.save, target.visit, {}, {}};
        if (row.vitals == current) return;
        row.vitals = current;
        if (row.cues.size() == cue_limit) row.cues.pop_front();
        row.cues.push_back({{++next_serial, std::min(amount, 1000.), direction, mask, amount >= 40.}, Clock::now()});
    }

    void mute_process(U::UObject* effect)
    {
        for (const auto* name : {STR("PostProcess_FX"), STR("PostProcessDirection")})
        {
            auto* component = object_field(effect, name);
            if (exact(component, STR("/Script/Engine.PostProcessComponent")) && component->GetOuterPrivate() == effect)
                stock::write_flag(component, STR("bEnabled"), false);
        }
    }

    void intercept(Iteration& call, U::UObject* context, U::UFunction* function, void* args)
    {
        if (!U::IsInGameThreadRaw() || !function || !context || call.OriginalFunctionCallPrevented()) return;
        static const U::FName effects{STR("Damage_Effects")}, pulse{STR("Pulse_Dmg_FX")}, sound{STR("DmgSfx")},
            speak{STR("Speak")}, begin{STR("ReceiveBeginPlay")}, reset{STR("Reset")},
            effect_class{STR("PPActor_Damage_BP_C")};
        const auto name = function->GetFName();
        const bool overlay = name == begin || name == reset;
        if (overlay ? context->GetClassPrivate()->GetFName() != effect_class :
            name != effects && name != pulse && name != sound && name != speak) return;
        if (overlay && !exact(context, damage_class)) return;
        auto* pawn = overlay ? object_field(context, STR("Player")) : context;
        if (!exact(pawn, player_class)) return;
        auto* world = static_cast<U::AActor*>(pawn)->GetWorld();
        const auto target = death::resident_hurt_target(world, pawn);
        if (!target) return;

        if (name == effects && args && script(function, player_class, 5, 0x178))
        {
            auto* amount = param<U::FDoubleProperty>(function, STR("Damage_Dealt"), 0, 8);
            auto* direction = structure(function, STR("HitDirection"), 8, sizeof(Point), vector_type);
            auto* damage = structure(function, STR("Damage_Struct"), 0x118, 0x58, damage_type);
            if (!amount || !direction || !damage) return;
            Point point{};
            std::memcpy(point.data(), direction->ContainerPtrToValuePtr<void>(args), sizeof(point));
            record(world, pawn, *target, amount->GetPropertyValueInContainer(args), point,
                   sound_mask(damage->GetStruct().Get(), damage->ContainerPtrToValuePtr<void>(args)));
        }
        else if ((name == pulse && script(function, player_class, 4, 0x170)) ||
                 (name == sound && script(function, player_class, 1, 0x58)))
            call.PreventOriginalFunctionCall();
        else if (name == speak && args && script(function, player_class, 1, sizeof(void*)))
        {
            auto* sound_arg = param<U::FObjectProperty>(function, STR("NewSound"), 0, sizeof(void*));
            auto* expected = object_field(pawn, STR("Vox_Hurt"));
            if (sound_arg && sound_arg->GetPropertyClass().Get() == find<U::UClass>(sound_type) && expected &&
                sound_arg->GetObjectPropertyValue(sound_arg->ContainerPtrToValuePtr<void>(args)) == expected)
                call.PreventOriginalFunctionCall();
        }
        else if (overlay && context->GetWorld() == world)
        {
            Point point{};
            double amount{};
            if (name == begin && script(function, damage_class, 0, 0))
            {
                auto* source = member<U::FDoubleProperty>(context, STR("Ammount"));
                auto* direction = member<U::FStructProperty>(context, STR("HitDirection"));
                if (direction && direction->GetStruct().Get() == find<U::UScriptStruct>(vector_type) &&
                    direction->GetSize() == sizeof(point))
                    std::memcpy(point.data(), direction->ContainerPtrToValuePtr<void>(context), sizeof(point));
                if (source) amount = source->GetPropertyValueInContainer(context);
            }
            else if (name == reset && args && script(function, damage_class, 2, 0x20))
            {
                auto* source = param<U::FDoubleProperty>(function, STR("DmgAmmount"), 0x18, 8);
                auto* direction = structure(function, STR("NewDirection"), 0, sizeof(point), vector_type);
                if (!source || !direction) return;
                std::memcpy(point.data(), direction->ContainerPtrToValuePtr<void>(args), sizeof(point));
                amount = source->GetPropertyValueInContainer(args);
            }
            else return;
            call.PreventOriginalFunctionCall();
            if (!call.OriginalFunctionCallPrevented()) return;
            record(world, pawn, *target, amount, point, 0);
            mute_process(context);
            if (name == begin)
            {
                stock::Call life{context, STR("/Script/Engine.Actor:SetLifeSpan"), 1, sizeof(float)};
                if (life.param<U::FFloatProperty>(STR("InLifespan"), 0, sizeof(float)))
                {
                    life.copy_at(0, .08f);
                    life.invoke(context);
                }
            }
        }
    }

    // Only the two reflected stock structures are initialized in these buffers.
    struct StructValue
    {
        U::FStructProperty* schema;
        void* buffer;
        StructValue(U::FStructProperty* property, void* memory) : schema(property), buffer(memory)
        {
            schema->InitializeValue_InContainer(buffer);
        }
        ~StructValue() { schema->DestroyValue_InContainer(buffer); }
    };

    bool show_overlay(U::UObject* pawn, const hurt::Cue& cue)
    {
        auto* pulse = find<U::UFunction>(STR("/Game/Classes/Player/Player_FP.Player_FP_C:Pulse_Dmg_FX"));
        auto* hit = structure(pulse, STR("Hit"), 0x20, 0xf8, hit_type);
        auto* damage = structure(pulse, STR("Damage"), 0x118, 0x58, damage_type);
        if (!script(pulse, player_class, 4, 0x170) || !hit || !damage ||
            !param<U::FDoubleProperty>(pulse, STR("Ammount"), 0, 8) ||
            !structure(pulse, STR("Direction"), 8, sizeof(Point), vector_type)) return false;
        alignas(16) std::array<std::byte, 0x170> arguments{};
        StructValue hit_value{hit, arguments.data()}, damage_value{damage, arguments.data()};
        std::memcpy(arguments.data(), &cue.amount, sizeof(cue.amount));
        std::memcpy(arguments.data() + 8, cue.direction.data(), sizeof(cue.direction));
        const U::FWeakObjectPtr player{pawn};
        pawn->ProcessEvent(pulse, arguments.data());
        if (player.Get() != pawn) return false;
        auto* effect = object_field(pawn, STR("DmgFX"));
        auto* amount = member<U::FDoubleProperty>(effect, STR("Ammount"));
        auto* direction = member<U::FStructProperty>(effect, STR("HitDirection"));
        auto* component = object_field(effect, STR("PostProcess_FX"));
        if (!exact(effect, damage_class) || object_field(effect, STR("Player")) != pawn ||
            effect->GetWorld() != pawn->GetWorld() || !exact(component, STR("/Script/Engine.PostProcessComponent")) ||
            component->GetOuterPrivate() != effect || flag(component, STR("bEnabled")) != true ||
            !amount || amount->GetPropertyValueInContainer(effect) != cue.amount || !direction ||
            direction->GetStruct().Get() != find<U::UScriptStruct>(vector_type) || direction->GetSize() != sizeof(Point))
            return false;
        Point observed{};
        std::memcpy(observed.data(), direction->ContainerPtrToValuePtr<void>(effect), sizeof(observed));
        return observed == cue.direction;
    }

    void play_audio(U::UObject* pawn, const hurt::Cue& cue)
    {
        auto* sound = find<U::UFunction>(STR("/Game/Classes/Player/Player_FP.Player_FP_C:DmgSfx"));
        auto* damage = structure(sound, STR("Damage_Struct"), 0, 0x58, damage_type);
        if (cue.mask && damage && script(sound, player_class, 1, 0x58))
        {
            const U::FWeakObjectPtr player{pawn};
            unsigned played{};
            for (const auto& channel : channels)
            {
                if (!(cue.mask & channel.bit) || (played & channel.bit)) continue;
                auto* policy = field<U::FDoubleProperty>(damage->GetStruct().Get(), channel.name);
                if (!policy) continue;
                alignas(16) std::array<std::byte, 0x58> arguments{};
                StructValue value{damage, arguments.data()};
                policy->SetPropertyValueInContainer(arguments.data(), 4.);
                pawn->ProcessEvent(sound, arguments.data());
                if (player.Get() != pawn) return;
                played |= channel.bit;
            }
        }
        if (!cue.voice) return;
        auto* speak = find<U::UFunction>(STR("/Game/Classes/Player/Player_FP.Player_FP_C:Speak"));
        auto* source = object_field(pawn, STR("Vox_Hurt"));
        auto* argument = param<U::FObjectProperty>(speak, STR("NewSound"), 0, sizeof(void*));
        auto* type = find<U::UClass>(sound_type);
        if (live(source) && type && source->IsA(type) && script(speak, player_class, 1, sizeof(void*)) &&
            argument && argument->GetPropertyClass().Get() == type)
        {
            const silverfish::native_player_callouts::SuppressCapture quiet;
            pawn->ProcessEvent(speak, &source);
        }
    }
}

namespace silverfish::native_guest_hurt
{
    void install_hooks()
    {
        if (hooks.front() != H::ERROR_ID) return;
        const auto options = H::FCallbackOptions{false, false, STR("SilverfishCoopNative"),
            STR("Route stock hurt feedback to its victim")};
        hooks[0] = H::RegisterProcessEventPreCallback(intercept, options);
        const auto script_hook = [](Iteration& call, U::UObject* context, U::FFrame& frame, void*) {
            if (frame.Object() == context) intercept(call, context, frame.Node(), frame.Locals());
        };
        hooks[1] = H::RegisterProcessLocalScriptFunctionPreCallback(script_hook, options);
        hooks[2] = H::RegisterProcessInternalPreCallback(script_hook, options);
        if (std::ranges::find(hooks, H::ERROR_ID) != hooks.end()) uninstall_hooks();
    }

    void uninstall_hooks()
    {
        for (auto& hook : hooks)
        {
            if (hook != H::ERROR_ID) H::UnregisterCallback(hook);
            hook = H::ERROR_ID;
        }
        victims = {};
        playback = {};
    }

    void queue_passive_damage(U::UWorld* world, U::UObject* pawn, U::UObject* save, double damage)
    {
        const auto target = death::resident_hurt_target(world, pawn);
        if (target && target->save == save) record(world, pawn, *target, damage, {}, 0);
    }

    void append_host(std::string& frame, U::UWorld* world)
    {
        if (!U::IsInGameThreadRaw()) return;
        const auto now = Clock::now();
        for (auto& victim : victims)
        {
            auto* pawn = victim.pawn.Get();
            if (!pawn) continue;
            while (!victim.cues.empty() && now - victim.cues.front().created >= cue_lifetime) victim.cues.pop_front();
            if (victim.cues.empty()) continue;
            const auto target = victim.world.Get() == world ? death::resident_hurt_target(world, pawn) : std::nullopt;
            if (!target || target->save != victim.save.Get() || target->visit != victim.visit)
            {
                victim = {};
                continue;
            }
            for (const auto& entry : victim.cues)
            {
                const auto& cue = entry.cue;
                const auto [x, y, z] = cue.direction;
                std::format_to(std::back_inserter(frame), "native-guest-hurt\t{}\t{}\t{}\t{}\t{}\t{}\t{}\n",
                    cue.serial, target->pawn, cue.amount, x, y, z, cue.mask);
            }
        }
    }

    std::string_view play(U::UWorld* world, U::UObject* pawn, U::UObject* save, std::string_view session,
        std::string_view visit, const Cue& cue)
    {
        if (!U::IsInGameThreadRaw() || !cue.serial || cue.serial >= serial_limit || !std::isfinite(cue.amount) ||
            cue.amount < 1. || cue.amount > 1000. || cue.mask > 15 || !bounded(cue.direction))
            return "native_hurt_cue_unavailable";
        const auto seat = native_guest_health::client_damage_seat(session, visit, true);
        if (!seat || seat->world != world || seat->pawn != pawn || !live(save) || object_field(pawn, STR("Save")) != save)
            return "native_hurt_victim_scope_changed";
        if (playback.world.Get() != world || playback.pawn.Get() != pawn || playback.save.Get() != save ||
            playback.session != session || playback.visit != visit)
            playback = {pawn, save, world, std::string{session}, std::string{visit}, 0};
        if (cue.serial <= playback.serial) return "guest hurt feedback already played";
        const auto before = vitals(save);
        if (!before || !show_overlay(pawn, cue) || playback.save.Get() != save || vitals(save) != before)
            return "native_hurt_overlay_unverified";
        playback.serial = cue.serial;
        play_audio(pawn, cue);
        return "guest hurt feedback played";
    }
}

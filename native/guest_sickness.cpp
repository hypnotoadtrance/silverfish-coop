#include "guest_sickness.hpp"

#include "anomaly_fields.hpp"
#include "enemy_loot.hpp"
#include "guest_health.hpp"
#include "guest_hurt.hpp"
#include "guest_regen.hpp"
#include "native_death.hpp"
#include "resident_party_view.hpp"
#include "session_observation.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <format>
#include <limits>
#include <optional>
#include <string_view>
#include <utility>

#include <LuaMadeSimple/LuaMadeSimple.hpp>
#include <Unreal/AActor.hpp>
#include <Unreal/CoreUObject/UObject/Class.hpp>
#include <Unreal/CoreUObject/UObject/UnrealType.hpp>
#include <Unreal/FFrame.hpp>
#include <Unreal/FWeakObjectPtr.hpp>
#include <Unreal/Hooks.hpp>
#include <Unreal/NameTypes.hpp>
#include <Unreal/UnrealInitializer.hpp>
#include <Unreal/UObjectGlobals.hpp>
#include <Unreal/World.hpp>

namespace
{
    namespace U = RC::Unreal;
    namespace Hook = U::Hook;
    using Lua = RC::LuaMadeSimple::Lua;
    using Clock = std::chrono::steady_clock;
    using Address = std::uintptr_t;
    using Iteration = Hook::TCallbackIterationData<void>;
    namespace sickness = silverfish::native_guest_sickness;

    constexpr auto pawn_path = STR("/Game/Classes/Player/Player_FP.Player_FP_C");
    constexpr auto instance_path = STR("/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C");
    constexpr auto infect_path = STR("/Game/Classes/Player/Player_FP.Player_FP_C:InfectPlayer");
    constexpr auto slow_path = STR("/Game/Classes/Player/Player_FP.Player_FP_C:SlowCheck");
    constexpr auto direct_path = STR("/Game/Classes/Player/Player_FP.Player_FP_C:Deal_DirectDamage");
    constexpr auto check_path = STR("/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C:Check_SaveFlag");
    constexpr auto add_path = STR("/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C:Add_PointTo_SaveFlag");
    constexpr auto shadow_class = STR("/Game/Classes/Anomalies/ShadowSphere_BP.ShadowSphere_BP_C");
    constexpr auto crossroads = STR("/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P.CrossRoads_P");
    constexpr auto effects_class = STR("/Game/Classes/Libraries/Fuctions_Lib/FL_GameEffects.FL_GameEffects_C");
    constexpr auto add_fatigue_path = STR("/Game/Classes/Libraries/Fuctions_Lib/FL_GameEffects.FL_GameEffects_C:Add_PlayerFatigue");
    constexpr auto find_passive_path = STR("/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C:FindPassiveEffect");
    constexpr auto resolve_psy_path = STR("/Game/Classes/Player/Player_FP.Player_FP_C:Resolve_PsyAttack");
    constexpr auto psy_path = STR("/Game/Classes/Player/Player_FP.Player_FP_C:PsyAttack");
    constexpr auto owner = STR("SilverfishCoopNative");
    constexpr auto max_entries = silverfish::session_observation::host_roster_limit;
    constexpr int max_flags = 16384;
    constexpr auto lease = std::chrono::seconds(2);
    constexpr std::uint64_t tick_limit = std::uint64_t{1} << 53;
    constexpr double severe_damage = 60.;

    bool opt_in(const char* name)
    {
        std::array<char, 2> value{};
        std::size_t size{};
        return getenv_s(&size, value.data(), value.size(), name) == 0 && size == value.size() && value[0] == '1';
    }

    bool enabled()
    {
        return opt_in("SILVERFISH_COOP_NATIVE_GUEST_SAVE") && opt_in("SILVERFISH_COOP_NATIVE_GUEST_SICKNESS");
    }

    bool fixtures()
    {
        return opt_in("SILVERFISH_COOP_NATIVE_FIXTURES") && opt_in("SILVERFISH_COOP_HEADLESS");
    }

    bool shadow_enabled()
    {
        return opt_in("SILVERFISH_COOP_NATIVE_ZONE") && opt_in("SILVERFISH_COOP_NATIVE_GUEST_SAVE");
    }

    bool resident_enabled()
    {
        return shadow_enabled() && opt_in("SILVERFISH_COOP_RESIDENT_TITLE");
    }

    bool sickness_routing{}, crossroads_routing{}, shadow_routing{};
    U::FName shadow_graph, resolve_psy_name;

    template <typename T>
    T* find(const U::TCHAR* path)
    {
        return U::UObjectGlobals::StaticFindObject<T*>(nullptr, nullptr, path);
    }

    template <typename T>
    T* field(U::UObject* object, const U::TCHAR* name)
    {
        auto* property = object ? U::CastField<T>(object->GetPropertyByNameInChain(name)) : nullptr;
        return property && property->GetArrayDim() == 1 ? property : nullptr;
    }

    U::UObject* object(U::UObject* owner, const U::TCHAR* name)
    {
        auto* property = field<U::FObjectProperty>(owner, name);
        return property ? property->GetObjectPropertyValue(property->ContainerPtrToValuePtr<void>(owner)) : nullptr;
    }

    template <typename T>
    T* parameter(U::UFunction* function, const U::TCHAR* name, int offset, bool output = false)
    {
        auto* property = field<T>(function, name);
        return property && property->HasAnyPropertyFlags(U::CPF_Parm) &&
            !property->HasAnyPropertyFlags(U::CPF_ReturnParm) &&
            property->HasAnyPropertyFlags(U::CPF_OutParm) == output &&
            property->GetOffset_Internal() == offset && offset + property->GetSize() <= function->GetParmsSize()
            ? property : nullptr;
    }

    U::UFunction* blueprint(const U::TCHAR* path, U::UClass* owner, int count, int size)
    {
        auto* function = find<U::UFunction>(path);
        return owner && function && function->GetOuterPrivate() == owner &&
            function->GetNumParms() == count && function->GetParmsSize() == size && !function->GetReturnProperty() &&
            !function->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) ? function : nullptr;
    }

    struct Schema
    {
        U::UFunction* infect{};
        U::UFunction* slow{};
        U::UFunction* check_flag{};
        U::UFunction* add_flag{};
        U::FIntProperty* amount{};
        U::FNameProperty* check_key{};
        U::FBoolProperty* check_found{};
        U::FIntProperty* check_value{};
        U::FNameProperty* add_key{};
        U::FIntProperty* add_value{};
        U::FBoolProperty* overwrite{};
        U::FBoolProperty* force_decrease{};
        U::FName sickness{}, fatigue{};
        U::UFunction* resolve_psy{};
        U::UFunction* add_fatigue{};
        U::UFunction* find_passive{};
        U::FObjectProperty* fatigue_instance{};
        U::FObjectProperty* fatigue_pawn{};
        U::FIntProperty* fatigue_delta{};
        U::FIntProperty* fatigue_value{};
        U::FNameProperty* passive_name{};
        U::FBoolProperty* passive_count{};
        U::FBoolProperty* passive_active{};
        U::FIntProperty* passive_instances{};
        U::FName mindful{}, bad_aura{}, trauma{}, attuned{};

        bool bind()
        {
            auto* pawn = find<U::UClass>(pawn_path);
            auto* instance = find<U::UClass>(instance_path);
            infect = blueprint(infect_path, pawn, 1, 4);
            slow = blueprint(slow_path, pawn, 0, 0);
            check_flag = blueprint(check_path, instance, 3, 16);
            add_flag = blueprint(add_path, instance, 4, 14);
            if (!infect || !slow || !check_flag || !add_flag) return false;
            amount = parameter<U::FIntProperty>(infect, STR("InfectionAmmount"), 0);
            check_key = parameter<U::FNameProperty>(check_flag, STR("Key"), 0);
            check_found = parameter<U::FBoolProperty>(check_flag, STR("Found"), 8, true);
            check_value = parameter<U::FIntProperty>(check_flag, STR("Value"), 12, true);
            add_key = parameter<U::FNameProperty>(add_flag, STR("KeyID"), 0);
            add_value = parameter<U::FIntProperty>(add_flag, STR("Value"), 8);
            overwrite = parameter<U::FBoolProperty>(add_flag, STR("Overwrite"), 12);
            force_decrease = parameter<U::FBoolProperty>(add_flag, STR("Force_Decrease"), 13);
            sickness = U::FName{STR("Sickness"), U::FNAME_Find};
            fatigue = U::FName{STR("Player_Fatigue"), U::FNAME_Find};
            if (shadow_routing)
            {
                resolve_psy = blueprint(resolve_psy_path, pawn, 1, 4);
                add_fatigue = blueprint(add_fatigue_path, find<U::UClass>(effects_class), 4, 28);
                find_passive = blueprint(find_passive_path, instance, 4, 16);
                fatigue_instance = parameter<U::FObjectProperty>(add_fatigue, STR("GameInstance"), 0);
                fatigue_delta = parameter<U::FIntProperty>(add_fatigue, STR("Difference"), 8);
                fatigue_pawn = parameter<U::FObjectProperty>(add_fatigue, STR("__WorldContext"), 16);
                fatigue_value = parameter<U::FIntProperty>(add_fatigue, STR("Fatigue_Value"), 24, true);
                passive_name = parameter<U::FNameProperty>(find_passive, STR("EffectName"), 0);
                passive_count = parameter<U::FBoolProperty>(find_passive, STR("CountInstances"), 8);
                passive_active = parameter<U::FBoolProperty>(find_passive, STR("EffectActive"), 9, true);
                passive_instances = parameter<U::FIntProperty>(find_passive, STR("Instances"), 12, true);
                mindful = U::FName{STR("Mindful"), U::FNAME_Add};
                bad_aura = U::FName{STR("BadAura"), U::FNAME_Add};
                trauma = U::FName{STR("LingeringTrauma"), U::FNAME_Add};
                attuned = U::FName{STR("AttunedMadness"), U::FNAME_Add};
            }
            return amount && check_key && check_found && check_value && add_key && add_value &&
                overwrite && force_decrease && !sickness.IsNone() && !fatigue.IsNone();
        }
    } schema;

    struct Flag
    {
        bool found{};
        std::int32_t value{};
        bool operator==(const Flag&) const = default;
    };

    struct Flags
    {
        U::FScriptMap* map{};
        U::FNameProperty* key{};
        U::FIntProperty* value{};
        U::FScriptMapLayout layout{};

        bool bind(U::UObject* save)
        {
            auto* property = field<U::FMapProperty>(save, STR("Flags"));
            key = property ? U::CastField<U::FNameProperty>(property->GetKeyProp()) : nullptr;
            value = property ? U::CastField<U::FIntProperty>(property->GetValueProp()) : nullptr;
            if (!key || !value || key->GetArrayDim() != 1 || value->GetArrayDim() != 1 ||
                key->GetSize() != sizeof(U::FName) || key->GetOffset_Internal() != 0 ||
                value->GetSize() != sizeof(std::int32_t) || !key->HasAnyPropertyFlags(U::CPF_HasGetValueTypeHash)) return false;
            layout = U::FScriptMap::GetScriptLayout(key->GetSize(), key->GetMinAlignment(),
                value->GetSize(), value->GetMinAlignment());
            if (value->GetOffset_Internal() != layout.ValueOffset) return false;
            map = property->ContainerPtrToValuePtr<U::FScriptMap>(save);
            return map && map->Num() >= 0 && map->Num() <= map->GetMaxIndex() && map->GetMaxIndex() <= max_flags;
        }

        void* find_value(const U::FName& name) const
        {
            return map->FindValue(&name, layout, [&](const void* raw) { return key->GetValueTypeHash(raw); },
                [&](const void* a, const void* b) { return key->Identical(a, b); });
        }

        Flag read(const U::FName& name) const
        {
            const auto* pair = find_value(name);
            return {pair != nullptr, pair ? value->GetPropertyValue(pair) : 0};
        }

        bool write(const U::FName& name, Flag before, std::int32_t expected) const
        {
            const auto count = map->Num();
            if (!before.found && map->GetMaxIndex() >= max_flags) return false;
            auto* pair = map->FindOrAdd(&name, layout, [&](const void* raw) { return key->GetValueTypeHash(raw); },
                [&](const void* a, const void* b) { return key->Identical(a, b); },
                [&](void* destination_key, void* destination_value) {
                    key->InitializeValue(destination_key);
                    key->SetPropertyValue(destination_key, name);
                    value->InitializeValue(destination_value);
                });
            if (!pair) return false;
            value->SetPropertyValue(pair, expected);
            return map->Num() == count + (before.found ? 0 : 1) && read(name) == Flag{true, expected};
        }

        void restore(const U::FName& name, Flag expected) const
        {
            const auto before = read(name);
            if (!before.found) return;
            if (expected.found)
            {
                write(name, before, expected.value);
                return;
            }
            const auto index = map->FindPairIndex(&name, layout, [&](const void* raw) { return key->GetValueTypeHash(raw); },
                [&](const void* a, const void* b) { return key->Identical(a, b); });
            if (index >= 0) map->RemoveAt(index, layout);
        }
    };

    enum VitalFlag : std::size_t { fatigue_flag, intox_flag, sickness_flag, vital_count };

    const auto& vital_names()
    {
        static const std::array names{U::FName{STR("Player_Fatigue")}, U::FName{STR("Player_Intox")}, U::FName{STR("Sickness")}};
        return names;
    }

    using VitalFlags = std::array<std::optional<std::int32_t>, vital_count>;

    bool apply_flags(const Flags& flags, const VitalFlags& values)
    {
        const auto& names = vital_names();
        std::array<Flag, vital_count> before{};
        std::array<bool, vital_count> changed{};
        for (std::size_t index = 0; index < names.size(); ++index)
        {
            if (!values[index]) continue;
            before[index] = flags.read(names[index]);
            changed[index] = before[index].value != *values[index];
            if (!changed[index] || flags.write(names[index], before[index], *values[index])) continue;
            for (std::size_t rollback = 0; rollback <= index; ++rollback)
                if (changed[rollback]) flags.restore(names[rollback], before[rollback]);
            return false;
        }
        return true;
    }

    using PassiveState = std::array<std::int32_t, vital_count>;

    PassiveState read_flags(const Flags& flags)
    {
        const auto& names = vital_names();
        return {flags.read(names[0]).value, flags.read(names[1]).value, flags.read(names[2]).value};
    }

    struct StockTick
    {
        PassiveState before{}, after{};
        bool severe{};

        bool valid() const
        {
            const auto fatigue_before = before[fatigue_flag], fatigue_after = after[fatigue_flag];
            const auto intox = before[intox_flag], illness = std::clamp(before[sickness_flag], 0, 120);
            return fatigue_before >= 0 && fatigue_before <= 100 && (fatigue_after == fatigue_before ||
                (fatigue_before < 15 && fatigue_after == 15)) && intox >= 0 && intox <= 100 &&
                after[intox_flag] == std::max(0, intox - 1) &&
                (after[sickness_flag] == illness || after[sickness_flag] == illness - 1) &&
                (!severe || illness >= 100) && (severe || before != after);
        }
    };

    struct LocalTick
    {
        U::FWeakObjectPtr pawn, save, slow, direct;
        std::string session, visit;
        const U::FFrame* active{};
        PassiveState before{};
        bool severe{};
        std::deque<sickness::ResidentTick> pending;
    };
    thread_local LocalTick local_tick;
    std::uint64_t next_tick{};

    bool local_tick_current()
    {
        const auto seat = silverfish::native_guest_health::client_damage_seat(local_tick.session, local_tick.visit, true);
        return seat && seat->pawn == local_tick.pawn.Get() && object(seat->pawn, STR("Save")) == local_tick.save.Get()
            && object(seat->instance, STR("SaveSlot_Ref")) == local_tick.save.Get();
    }

    void slow_pre(U::UObject* pawn, U::FFrame& frame)
    {
        if (local_tick.active || frame.Node() != local_tick.slow.Get() || pawn != local_tick.pawn.Get() ||
            frame.Object() != pawn || !local_tick_current()) return;
        auto* dead = field<U::FBoolProperty>(pawn, STR("Dead"));
        Flags flags;
        if (!dead || dead->GetPropertyValueInContainer(pawn) || !flags.bind(local_tick.save.Get())) return;
        local_tick.before = read_flags(flags);
        local_tick.severe = false;
        local_tick.active = &frame;
    }

    void slow_post(const U::FFrame& frame)
    {
        if (local_tick.active != &frame) return;
        local_tick.active = nullptr;
        Flags flags;
        if (!local_tick_current() || !flags.bind(local_tick.save.Get()) || next_tick + 1 >= tick_limit ||
            local_tick.pending.size() >= 8) return;
        const StockTick tick{local_tick.before, read_flags(flags), local_tick.severe};
        if (!tick.valid()) return;
        local_tick.pending.push_back({++next_tick, std::format("{},{},{},{},{},{},{}",
            tick.before[sickness_flag], tick.after[sickness_flag], tick.before[intox_flag], tick.after[intox_flag],
            tick.before[fatigue_flag], tick.after[fatigue_flag], tick.severe ? 1 : 0)});
    }

    std::optional<StockTick> tick_body(std::string_view body)
    {
        std::array<std::int32_t, 7> values{};
        for (std::size_t index = 0; index < values.size(); ++index)
        {
            const auto separator = body.find(',');
            if ((index + 1 == values.size()) != (separator == body.npos)) return {};
            const auto part = body.substr(0, separator);
            if (part.empty() || part.size() > 11) return {};
            const auto parsed = std::from_chars(part.data(), part.data() + part.size(), values[index]);
            if (parsed.ec != std::errc{} || parsed.ptr != part.data() + part.size()) return {};
            if (separator != body.npos) body.remove_prefix(separator + 1);
        }
        if (values[6] != 0 && values[6] != 1) return {};
        const StockTick tick{{values[4], values[2], values[0]}, {values[5], values[3], values[1]}, values[6] == 1};
        return tick.valid() ? std::optional{tick} : std::nullopt;
    }

    struct Proof
    {
        int infect_reads{}, infect_writes{}, slow_reads{}, slow_writes{};
        Flag previous{}, current{}, host{};
        std::string_view status{"watching"};
        bool quarantined{};
    };

    struct Entry
    {
        U::FWeakObjectPtr pawn{}, guest{}, stock{}, instance{};
        Clock::time_point expires{};
        Proof proof{};
        std::uint64_t generation{};
    };

    std::array<Entry, max_entries> entries{};
    Hook::GlobalCallbackId callback = Hook::ERROR_ID;
    Hook::GlobalCallbackId shadow_feedback_callback = Hook::ERROR_ID;
    thread_local U::FFrame* shadow_feedback_frame{};
    thread_local U::FWeakObjectPtr shadow_feedback_pawn;
    thread_local Entry* barter_psy_scope{};
    thread_local Entry* food_infection_scope{};
    std::atomic<std::uint64_t> generation{1};
    bool schema_bound{};

    Address address(U::UObject* object) { return reinterpret_cast<Address>(object); }

    Entry* entry_for(U::UObject* object)
    {
        if (!object) return nullptr;
        const auto active = generation.load(std::memory_order_acquire);
        const auto found = std::ranges::find_if(entries, [&](const Entry& entry) {
            return entry.generation == active && entry.pawn.Get() == object;
        });
        return found == entries.end() ? nullptr : &*found;
    }

    Entry* entry_for(Address requested)
    {
        if (!requested) return nullptr;
        const auto active = generation.load(std::memory_order_acquire);
        const auto found = std::ranges::find_if(entries, [&](const Entry& entry) {
            return entry.generation == active && address(entry.pawn.Get()) == requested;
        });
        return found == entries.end() ? nullptr : &*found;
    }

    bool current(const Entry& entry)
    {
        return entry.generation == generation.load(std::memory_order_acquire) && Clock::now() < entry.expires &&
            silverfish::native_guest_regen::qualifies_detached_guest(entry.pawn.Get(), entry.guest.Get(), entry.stock.Get());
    }

    void* output(U::FFrame& frame, U::FProperty* property)
    {
        auto* item = frame.OutParms();
        void* data{};
        for (int remaining = frame.Node()->GetNumParms(); item && remaining > 0; --remaining, item = item->NextOutParm)
        {
            if (item->Property != property) continue;
            if (data) return nullptr;
            data = item->PropAddr;
        }
        return item ? nullptr : data;
    }

    enum class PsychicSource { None, ShadowSphere, Observer, Skinflint };

    PsychicSource psychic_source(U::FFrame* resolve, U::UObject* pawn)
    {
        auto* method = resolve ? resolve->Node() : nullptr;
        auto* type = pawn ? pawn->GetClassPrivate() : nullptr;
        if (!method || method->GetFName() != resolve_psy_name || resolve->Object() != pawn ||
            !type || type != method->GetOuterPrivate() || type->GetPathName() != pawn_path) return PsychicSource::None;
        auto* controller = object(pawn, STR("Controller"));
        auto* connection = object(controller, STR("Player"));
        auto* world = static_cast<U::AActor*>(pawn)->GetWorld();
        auto* driver = object(world, STR("NetDriver"));
        if (!controller || !connection || !driver || !world ||
            object(connection, STR("Driver")) != driver || object(connection, STR("PlayerController")) != controller)
            return PsychicSource::None;
        if (barter_psy_scope && barter_psy_scope->pawn.Get() == pawn) return PsychicSource::Skinflint;
        auto* previous = resolve->PreviousFrame();
        for (int depth = 0; previous && depth < 8; ++depth, previous = previous->PreviousFrame())
        {
            auto* source = previous->Object();
            auto* node = previous->Node();
            auto* source_type = source ? source->GetClassPrivate() : nullptr;
            if (node && node->GetFName() == shadow_graph && source_type && source_type == node->GetOuterPrivate() &&
                source_type->GetPathName() == shadow_class && object(source, STR("AttackTarget")) == pawn &&
                static_cast<U::AActor*>(source)->GetWorld() == world) return PsychicSource::ShadowSphere;
            if (source && silverfish::native_anomaly_fields::exact_observer_gaze(source, pawn))
                return PsychicSource::Observer;
        }
        return PsychicSource::None;
    }

    bool redirect_psy(Iteration& iteration, U::UObject* receiver, U::FFrame& frame)
    {
        if (!shadow_routing || !frame.Node()) return false;
        if (!schema_bound || !schema.resolve_psy)
        {
            if (psychic_source(&frame, receiver) == PsychicSource::None) return false;
            iteration.PreventOriginalFunctionCall();
            return true;
        }
        if (!frame.Locals()) return false;
        const bool resolve = frame.Node() == schema.resolve_psy;
        const bool fatigue = frame.Node() == schema.add_fatigue;
        const bool passive = frame.Node() == schema.find_passive;
        if (!resolve && !fatigue && !passive) return false;
        auto* parent = resolve ? &frame : frame.PreviousFrame();
        auto* pawn = parent ? parent->Object() : nullptr;
        const auto source = psychic_source(parent, pawn);
        if (source == PsychicSource::None) return false;
        auto* scope = source == PsychicSource::Skinflint ? barter_psy_scope : entry_for(pawn);
        Flags guest, host;
        const bool qualified = scope && current(*scope) && !scope->proof.quarantined
            && guest.bind(scope->guest.Get()) && host.bind(scope->stock.Get());
        if (resolve)
        {
            int count{};
            if (!qualified || !schema.fatigue_instance || !schema.fatigue_delta || !schema.fatigue_pawn || !schema.fatigue_value ||
                !schema.passive_name || !schema.passive_count || !schema.passive_active || !schema.passive_instances ||
                !silverfish::native_enemy_loot::count_save_passive(scope->guest.Get(), schema.mindful, count))
                iteration.PreventOriginalFunctionCall();
            else if (shadow_feedback_callback != Hook::ERROR_ID && !shadow_feedback_frame)
            {
                shadow_feedback_frame = &frame;
                shadow_feedback_pawn = pawn;
            }
            return true;
        }
        // Psychic effects on a guest must never mutate the session's host save.
        iteration.PreventOriginalFunctionCall();
        if (!iteration.OriginalFunctionCallPrevented() || !qualified) return true;
        auto* locals = frame.Locals();
        auto* save = scope->guest.Get();
        if (passive)
        {
            if (!schema.passive_name || !schema.passive_count || !schema.passive_active || !schema.passive_instances)
                return true;
            auto* found = output(frame, schema.passive_active);
            auto* count = output(frame, schema.passive_instances);
            if (!found || !count || receiver != scope->instance.Get()) return true;
            const auto name = schema.passive_name->GetPropertyValueInContainer(locals);
            std::int32_t present{}, attuned{};
            const bool stacks = schema.passive_count->GetPropertyValueInContainer(locals);
            if ((name != schema.mindful && name != schema.bad_aura) ||
                !silverfish::native_enemy_loot::count_save_passive(save, name, present) ||
                (stacks && !silverfish::native_enemy_loot::count_save_passive(save, schema.attuned, attuned))) present = 0;
            schema.passive_active->SetPropertyValue(found, present > 0);
            if (present > 0 && stacks && attuned > 0 && guest.read(schema.fatigue).value >= 75) ++present;
            schema.passive_instances->SetPropertyValue(count, stacks ? present : static_cast<int>(present > 0));
            return true;
        }
        if (!schema.fatigue_instance || !schema.fatigue_delta || !schema.fatigue_pawn || !schema.fatigue_value)
            return true;
        auto* value = output(frame, schema.fatigue_value);
        if (!value || schema.fatigue_instance->GetObjectPropertyValue(
                schema.fatigue_instance->ContainerPtrToValuePtr<void>(locals)) != scope->instance.Get() ||
            schema.fatigue_pawn->GetObjectPropertyValue(schema.fatigue_pawn->ContainerPtrToValuePtr<void>(locals)) != pawn) return true;
        const auto before = guest.read(schema.fatigue);
        const auto canonical = host.read(schema.fatigue);
        schema.fatigue_value->SetPropertyValue(value, before.value);
        const auto amount = schema.fatigue_delta->GetPropertyValueInContainer(locals);
        std::int32_t trauma{};
        const auto minimum = source == PsychicSource::Skinflint ? 1 : source == PsychicSource::Observer ? 4 : 6;
        if (amount < minimum || amount > 100 || !silverfish::native_enemy_loot::count_save_passive(save, schema.trauma, trauma))
            return true;
        const auto next = std::clamp<std::int64_t>(static_cast<std::int64_t>(before.value) + amount, trauma > 0 ? 15 : 0, 100);
        if (guest.write(schema.fatigue, before, static_cast<std::int32_t>(next)) && current(*scope)
            && host.read(schema.fatigue) == canonical)
            schema.fatigue_value->SetPropertyValue(value, static_cast<std::int32_t>(next));
        return true;
    }

    std::optional<std::int32_t> write_value(bool infect, U::FFrame& caller, void* locals, Flag before)
    {
        const auto value = schema.add_value->GetPropertyValueInContainer(locals);
        const bool overwrite = schema.overwrite->GetPropertyValueInContainer(locals);
        const bool force = schema.force_decrease->GetPropertyValueInContainer(locals);
        if (infect)
        {
            if (!caller.Locals() || overwrite || force) return {};
            const auto amount = schema.amount->GetPropertyValueInContainer(caller.Locals());
            if (amount > 0 ? value < 1 || value > amount : amount >= 0 || value != amount || before.value <= 0) return {};
        }
        else if (overwrite && force && value >= 0 && value <= 120) return value;
        else if (overwrite || force || value != -1 || !before.found) return {};
        const auto sum = static_cast<std::int64_t>(before.value) + value;
        if (sum < std::numeric_limits<std::int32_t>::min() || sum > std::numeric_limits<std::int32_t>::max()) return {};
        return static_cast<std::int32_t>(sum);
    }

    // Only direct Blueprint callers with the exact personal keys are subject
    // to redirection. Nothing changes the GameInstance save pointer or cache.
    void redirect(Iteration& iteration, U::UObject* receiver, U::FFrame& frame, void*)
    {
        if (!U::IsInGameThreadRaw() || iteration.OriginalFunctionCallPrevented()) return;
        if (frame.Node() == local_tick.slow.Get()) slow_pre(receiver, frame);
        if (redirect_psy(iteration, receiver, frame)) return;
        if (!(sickness_routing || crossroads_routing || food_infection_scope) || !schema_bound) return;
        const bool lookup = frame.Node() == schema.check_flag;
        if (!lookup && frame.Node() != schema.add_flag) return;
        auto* caller = frame.PreviousFrame();
        if (!caller || frame.Object() != receiver) return;
        const bool infect = caller->Node() == schema.infect;
        if (!infect && caller->Node() != schema.slow) return;
        auto* food = infect && food_infection_scope && caller->Object() == food_infection_scope->pawn.Get()
            ? food_infection_scope : nullptr;
        auto* entry = food ? food : entry_for(caller->Object());
        auto* locals = frame.Locals();
        if (!entry || !locals || receiver != entry->instance.Get()) return;
        if (!food && !sickness_routing)
        {
            auto* pawn = entry->pawn.Get();
            auto* world = pawn ? static_cast<U::AActor*>(pawn)->GetWorld() : nullptr;
            if (!world || world->GetPathName() != crossroads) return;
        }
        const auto key = (lookup ? schema.check_key : schema.add_key)->GetPropertyValueInContainer(locals);
        if (key != schema.sickness && (!lookup || !infect || key != schema.fatigue)) return;

        iteration.PreventOriginalFunctionCall();
        if (!iteration.OriginalFunctionCallPrevented()) return;
        auto& proof = entry->proof;
        Flags detached, stock;
        const bool qualified = !proof.quarantined && current(*entry) &&
            detached.bind(entry->guest.Get()) && stock.bind(entry->stock.Get());
        if (lookup)
        {
            auto* found = output(frame, schema.check_found);
            auto* value = output(frame, schema.check_value);
            if (!found || !value || found == value || reinterpret_cast<Address>(value) % alignof(std::int32_t))
            {
                if (!proof.quarantined) proof.status = "refused_stock_output";
                return;
            }
            const auto observed = qualified ? detached.read(key) : Flag{};
            schema.check_found->SetPropertyValue(found, observed.found);
            schema.check_value->SetPropertyValue(value, observed.value);
            if (!qualified)
            {
                if (!proof.quarantined) proof.status = "refused_detached_binding";
                return;
            }
            ++(infect ? proof.infect_reads : proof.slow_reads);
            return;
        }
        if (!qualified)
        {
            if (!proof.quarantined) proof.status = "refused_detached_binding";
            return;
        }
        const auto before = detached.read(key);
        const auto host = stock.read(key);
        const auto expected = write_value(infect, *caller, locals, before);
        if (!expected) { proof.status = "refused_stock_write_parameters"; return; }
        const auto wrote = detached.write(key, before, *expected);
        proof.previous = before;
        proof.current = detached.read(key);
        proof.host = stock.read(key);
        if (!wrote || !current(*entry) || proof.host != host || proof.current != Flag{true, *expected})
        {
            proof.status = "mutation_unverified_stock_sickness_readback";
            proof.quarantined = true;
            return;
        }
        ++(infect ? proof.infect_writes : proof.slow_writes);
        proof.status = infect ? "redirected_infection" : "redirected_sickness_tick";
    }

    bool available() { return U::IsInGameThreadRaw() && callback != Hook::ERROR_ID; }

    int is_shadow_feedback(const Lua& lua)
    {
        const bool queried = available() && shadow_feedback_frame && lua.get_stack_size() == 1 && lua.is_integer(1);
        lua.set_bool(queried && address(shadow_feedback_pawn.Get()) == static_cast<Address>(lua.get_integer()));
        return 1;
    }

    int result(const Lua& lua, bool ok, std::string_view status)
    {
        lua.set_bool(ok);
        lua.set_string(status);
        return 2;
    }

    std::pair<bool, std::string_view> renew(U::UObject* pawn, U::UObject* guest, U::UObject* stock)
    {
        if (!available() || !pawn || !guest || !stock || guest == stock) return {false, "refused_sickness_scope"};
        if (!schema_bound) schema_bound = schema.bind();
        if (!schema_bound) return {false, "refused_stock_sickness_schema"};
        auto* instance = object(pawn, STR("As Game Instance FP"));
        auto* existing = entry_for(pawn);
        if (!silverfish::native_guest_regen::qualifies_detached_guest(pawn, guest, stock))
            return {false, "refused_detached_binding"};
        if (existing && existing->guest.Get() == guest && existing->stock.Get() == stock && existing->instance.Get() == instance)
        {
            existing->expires = Clock::now() + lease;
            return {true, existing->proof.status};
        }
        Flags detached_flags, stock_flags;
        if (!detached_flags.bind(guest) || !stock_flags.bind(stock)) return {false, "refused_detached_binding"};
        const auto active = generation.load(std::memory_order_acquire);
        const auto empty = std::ranges::find_if(entries, [active](const Entry& entry) {
            return entry.generation != active || !entry.pawn.Get();
        });
        if (!existing && empty == entries.end()) return {false, "refused_sickness_roster_full"};
        auto& entry = existing ? *existing : *empty;
        entry = {};
        entry.pawn = pawn;
        entry.guest = guest;
        entry.stock = stock;
        entry.instance = instance;
        entry.expires = Clock::now() + lease;
        entry.generation = active;
        return {true, entry.proof.status};
    }

    int set_scope(const Lua& lua)
    {
        if (!available() || lua.get_stack_size() != 3 || !lua.is_integer(1) || !lua.is_integer(2) || !lua.is_integer(3))
            return result(lua, false, "refused_sickness_scope");
        const auto pawn_address = lua.get_integer();
        const auto guest_address = lua.get_integer();
        const auto stock_address = lua.get_integer();
        if (pawn_address <= 0 || guest_address <= 0 || stock_address <= 0 || guest_address == stock_address)
            return result(lua, false, "refused_sickness_scope");
        auto* existing = entry_for(static_cast<Address>(pawn_address));
        auto* pawn = existing ? existing->pawn.Get() : nullptr;
        if (!pawn)
            U::UObjectGlobals::ForEachUObject([&](U::UObject* candidate, int, int) {
                if (address(candidate) != static_cast<Address>(pawn_address)) return RC::LoopAction::Continue;
                pawn = candidate;
                return RC::LoopAction::Break;
            });
        auto* guest = object(pawn, STR("Save"));
        auto* instance = object(pawn, STR("As Game Instance FP"));
        auto* stock = object(instance, STR("SaveSlot_Ref"));
        if (address(guest) != static_cast<Address>(guest_address) || address(stock) != static_cast<Address>(stock_address))
            return result(lua, false, "refused_detached_binding");
        const auto [ok, status] = renew(pawn, guest, stock);
        return result(lua, ok, status);
    }

    int read(const Lua& lua)
    {
        if (!available() || !schema_bound || lua.get_stack_size() != 1 || !lua.is_integer(1)) return 0;
        const auto requested = lua.get_integer();
        auto* entry = requested > 0 ? entry_for(static_cast<Address>(requested)) : nullptr;
        if (!entry || !current(*entry)) return 0;
        Flags guest, stock;
        if (!guest.bind(entry->guest.Get()) || !stock.bind(entry->stock.Get())) return 0;
        const auto value = guest.read(schema.sickness);
        const auto canonical = stock.read(schema.sickness);
        const auto& proof = entry->proof;
        lua.set_string(proof.status);
        lua.set_integer(proof.infect_reads);
        lua.set_integer(proof.infect_writes);
        lua.set_integer(proof.slow_reads);
        lua.set_integer(proof.slow_writes);
        lua.set_integer(value.value);
        lua.set_integer(canonical.value);
        lua.set_integer(proof.previous.value);
        lua.set_integer(proof.current.value);
        return 9;
    }

    int clear(const Lua& lua)
    {
        if (!available() || lua.get_stack_size() > 1 || (lua.get_stack_size() && !lua.is_integer(1))) return 0;
        if (!lua.get_stack_size()) silverfish::native_guest_sickness::clear_scope();
        else if (const auto requested = lua.get_integer(); requested > 0)
        {
            if (auto* entry = entry_for(static_cast<Address>(requested))) *entry = {};
        }
        return 0;
    }

    int probe(const Lua& lua)
    {
        if (!available() || !fixtures() || !schema_bound || lua.get_stack_size() != 2 ||
            !lua.is_integer(1) || !lua.is_integer(2)) return result(lua, false, "refused_sickness_fixture");
        const auto requested = lua.get_integer();
        const auto input = lua.get_integer();
        auto* entry = requested > 0 ? entry_for(static_cast<Address>(requested)) : nullptr;
        if (!entry || !current(*entry) || entry->proof.quarantined || input == 0 || input < -120 || input > 120)
            return result(lua, false, "refused_sickness_fixture");
        Flags guest, stock;
        if (!guest.bind(entry->guest.Get()) || !stock.bind(entry->stock.Get()))
            return result(lua, false, "refused_sickness_fixture_flags");
        const auto previous = guest.read(schema.sickness);
        const auto host = stock.read(schema.sickness);
        const auto reads = entry->proof.infect_reads;
        const auto writes = entry->proof.infect_writes;
        auto amount = static_cast<std::int32_t>(input);
        entry->pawn.Get()->ProcessEvent(schema.infect, &amount);
        const auto expected_writes = input > 0 || previous.value > 0 ? 1 : 0;
        if (!current(*entry) || host != stock.read(schema.sickness) || entry->proof.infect_reads != reads + 1 ||
            entry->proof.infect_writes != writes + expected_writes)
        {
            entry->proof.status = "mutation_unverified_stock_sickness_fixture";
            entry->proof.quarantined = true;
            return result(lua, false, entry->proof.status);
        }
        return result(lua, true, "stock_infection_verified");
    }
}

bool silverfish::native_guest_sickness::read_exact(RC::Unreal::UObject* pawn, RC::Unreal::UObject* detached,
                                                   RC::Unreal::UObject* stock, SicknessSnapshot& out)
{
    if (!available() || !schema_bound) return false;
    auto* entry = entry_for(pawn);
    if (!entry || entry->guest.Get() != detached || entry->stock.Get() != stock ||
        !current(*entry) || entry->proof.quarantined) return false;
    Flags guest, host;
    if (!guest.bind(detached) || !host.bind(stock)) return false;
    const auto personal = guest.read(schema.sickness);
    const auto canonical = host.read(schema.sickness);
    out = {personal.value, canonical.value, personal.found, canonical.found,
        entry->proof.infect_reads, entry->proof.infect_writes};
    return true;
}

bool silverfish::native_guest_sickness::read_passive_amplification(RC::Unreal::UObject* save, std::int32_t& bonus)
{
    const U::FName name{STR("Player_Fatigue"), U::FNAME_Find};
    Flags flags;
    if (name.IsNone() || !flags.bind(save)) return false;
    bonus = 0;
    if (flags.read(name).value < 75) return true;
    std::int32_t attuned{};
    if (!silverfish::native_enemy_loot::count_save_passive(
            save, U::FName{STR("AttunedMadness"), U::FNAME_Find}, attuned)) return false;
    bonus = attuned > 0 ? 1 : 0;
    return true;
}

bool silverfish::native_guest_sickness::food_infection(RC::Unreal::UObject* pawn, RC::Unreal::UObject* detached,
                                                      RC::Unreal::UObject* stock, std::int32_t dose,
                                                      std::int32_t& sickness, bool apply)
{
    if (!available() || food_infection_scope || dose == 0 || dose < -120 ||
        !silverfish::native_guest_regen::qualifies_detached_guest(pawn, detached, stock)) return false;
    if (!schema_bound) schema_bound = schema.bind();
    Flags guest, host;
    if (!schema_bound || !guest.bind(detached) || !host.bind(stock)) return false;
    const auto before = guest.read(schema.sickness);
    if (dose > 0 && (before.value > std::numeric_limits<std::int32_t>::max() - dose ||
        (!before.found && guest.map->GetMaxIndex() >= max_flags - 1))) return false;
    sickness = before.value;
    if (!apply) return true;

    const auto canonical = host.read(schema.sickness);
    Entry scope{pawn, detached, stock, object(pawn, STR("As Game Instance FP")),
        Clock::now() + lease, {}, generation.load(std::memory_order_acquire)};
    struct Restore { ~Restore() { food_infection_scope = nullptr; } } restore;
    food_infection_scope = &scope;
    auto amount = dose;
    pawn->ProcessEvent(schema.infect, &amount);
    const auto after = guest.read(schema.sickness);
    if (!current(scope) || scope.proof.quarantined || scope.proof.infect_reads != 1 || host.read(schema.sickness) != canonical)
        return false;
    if (dose < 0 && before.value <= 0) return scope.proof.infect_writes == 0 && after == before;
    if (scope.proof.infect_writes != 1 || scope.proof.previous != before || scope.proof.current != after || !after.found ||
        (dose < 0 ? after.value != before.value + dose : after.value <= before.value || after.value > before.value + dose)) return false;
    sickness = after.value;
    return true;
}

bool silverfish::native_guest_sickness::barter_psy(U::UObject* pawn, U::UObject* detached, U::UObject* stock,
                                                std::int32_t amount, bool apply)
{
    if (!available() || !shadow_routing || barter_psy_scope || amount < 1 || amount > 100) return false;
    if (!schema_bound) schema_bound = schema.bind();
    Flags guest, host;
    auto* effect = blueprint(psy_path, find<U::UClass>(pawn_path), 1, 4);
    if (!schema_bound || !schema.resolve_psy || !schema.fatigue_instance || !schema.fatigue_delta ||
        !schema.fatigue_pawn || !schema.fatigue_value || !schema.passive_name || !schema.passive_count ||
        !schema.passive_active || !schema.passive_instances || !parameter<U::FIntProperty>(effect, STR("Fatigue"), 0) ||
        !silverfish::native_guest_regen::qualifies_detached_guest(pawn, detached, stock) ||
        !guest.bind(detached) || !host.bind(stock)) return false;
    std::int32_t count{};
    if (!silverfish::native_enemy_loot::count_save_passive(detached, schema.mindful, count) ||
        !silverfish::native_enemy_loot::count_save_passive(detached, schema.bad_aura, count) ||
        !silverfish::native_enemy_loot::count_save_passive(detached, schema.trauma, count)) return false;
    if (!apply) return true;
    Entry scope{pawn, detached, stock, object(pawn, STR("As Game Instance FP")),
        Clock::now() + lease, {}, generation.load(std::memory_order_acquire)};
    struct Restore { ~Restore() { barter_psy_scope = nullptr; } } restore;
    barter_psy_scope = &scope;
    pawn->ProcessEvent(effect, &amount);
    return true;
}

bool silverfish::native_guest_sickness::project_vital_flags(U::UObject* private_save,
    const std::array<std::optional<std::int32_t>, 3>& values)
{
    constexpr auto excluded = static_cast<U::EObjectFlags>(U::RF_ClassDefaultObject | U::RF_ArchetypeObject |
        U::RF_BeginDestroyed | U::RF_FinishDestroyed);
    if (!U::IsInGameThreadRaw() || !private_save || private_save->IsUnreachable() ||
        private_save->HasAnyFlags(excluded) || !private_save->GetOuterPrivate() ||
        private_save->GetOuterPrivate()->GetPathName() != STR("/Engine/Transient")) return false;
    Flags flags;
    return flags.bind(private_save) && apply_flags(flags, values);
}

void sickness::observe_local_tick(U::UObject* pawn, U::UObject* save, std::string_view session, std::string_view visit)
{
    if (!available() || !resident_enabled()) return;
    if (local_tick.pawn.Get() == pawn && local_tick.save.Get() == save &&
        local_tick.session == session && local_tick.visit == visit) return;
    local_tick = {};
    auto* slow = find<U::UFunction>(slow_path);
    auto* direct = find<U::UFunction>(direct_path);
    if (!pawn || !save || !slow || slow->GetOuterPrivate() != pawn->GetClassPrivate() || slow->GetNumParms() ||
        slow->GetReturnProperty() || slow->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) || !direct ||
        direct->GetOuterPrivate() != pawn->GetClassPrivate() || direct->GetNumParms() != 4 ||
        direct->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) || direct->GetReturnProperty()) return;
    local_tick.pawn = pawn;
    local_tick.save = save;
    local_tick.slow = slow;
    local_tick.direct = direct;
    local_tick.session = session;
    local_tick.visit = visit;
}

void sickness::retire_local_tick()
{
    if (U::IsInGameThreadRaw()) local_tick = {};
}

const sickness::ResidentTick* sickness::pending_local_tick()
{
    return U::IsInGameThreadRaw() && !local_tick.pending.empty() && local_tick_current() ? &local_tick.pending.front() : nullptr;
}

void sickness::consume_local_tick(std::uint64_t sequence)
{
    if (const auto* tick = pending_local_tick(); tick && tick->sequence == sequence) local_tick.pending.pop_front();
}

void sickness::note_local_sickness_damage(U::UObject* pawn, U::UFunction* function, U::FFrame* frame)
{
    if (!local_tick.active || !frame || frame->PreviousFrame() != local_tick.active || frame->Object() != pawn ||
        local_tick.pawn.Get() != pawn || local_tick.direct.Get() != function || !frame->Locals()) return;
    auto* amount = parameter<U::FDoubleProperty>(function, STR("Damage"), 0);
    auto* instigator = parameter<U::FObjectProperty>(function, STR("Instagator"), 8);
    auto* cancel = parameter<U::FBoolProperty>(function, STR("ForceScopeCancel"), 0x20);
    auto* args = frame->Locals();
    local_tick.severe = local_tick.severe || (amount && instigator && cancel &&
        amount->GetPropertyValueInContainer(args) == severe_damage &&
        !instigator->GetObjectPropertyValue(instigator->ContainerPtrToValuePtr<void>(args)) &&
        cancel->GetPropertyValueInContainer(args));
}

std::string_view sickness::apply_detached_tick(U::UObject* pawn, U::UObject* detached, U::UObject* stock,
    std::string_view body)
{
    namespace death = silverfish::native_death;
    const auto tick = tick_body(body);
    if (!tick) return "native_passive_tick_invalid";
    if (!silverfish::native_guest_regen::qualifies_detached_guest(pawn, detached, stock))
        return "native_passive_tick_owner";
    auto* actor = static_cast<U::AActor*>(pawn);
    auto* world = actor->GetWorld();
    auto* dead = field<U::FBoolProperty>(pawn, STR("Dead"));
    if (!world || !dead || dead->GetPropertyValueInContainer(pawn) ||
        silverfish::native_resident_party_view::downed(world, actor)) return "native_passive_tick_inactive";
    Flags flags;
    if (!flags.bind(detached)) return "native_passive_tick_schema";
    const auto current = read_flags(flags);

    VitalFlags result;
    const auto before_sick = tick->before[sickness_flag];
    const auto after_sick = tick->after[sickness_flag];
    const bool decayed = after_sick < std::clamp(before_sick, 0, 120);
    if (before_sick != after_sick)
    {
        // Retain any unrelated dose applied on the authority during this tick.
        if (current[sickness_flag] == before_sick) result[sickness_flag] = after_sick;
        else if (decayed && current[sickness_flag] > 0) result[sickness_flag] = current[sickness_flag] - 1;
    }
    if (tick->before[intox_flag] != tick->after[intox_flag] && current[intox_flag] > 0)
        result[intox_flag] = current[intox_flag] - 1;
    if (tick->before[fatigue_flag] != tick->after[fatigue_flag] && current[fatigue_flag] == tick->before[fatigue_flag])
        result[fatigue_flag] = tick->after[fatigue_flag];

    auto* hp = field<U::FDoubleProperty>(detached, STR("PlayerHealth"));
    auto* delay = field<U::FDoubleProperty>(pawn, STR("Regen_Delay"));
    auto* max_delay = field<U::FDoubleProperty>(pawn, STR("Max_RegenDelay"));
    auto* actor_sickness = field<U::FIntProperty>(pawn, STR("Sickness"));
    auto* actor_intox = field<U::FIntProperty>(pawn, STR("Intoxication"));
    if (!hp || !delay || !max_delay || !actor_sickness || !actor_intox) return "native_passive_tick_schema";
    const auto initial = hp->GetPropertyValueInContainer(detached);
    const auto recovery_delay = max_delay->GetPropertyValueInContainer(pawn);
    if (!std::isfinite(initial) || initial <= 0. || !std::isfinite(recovery_delay) || recovery_delay < 0.)
        return "native_passive_tick_inactive";
    const auto after_hp = initial - (tick->severe ? severe_damage : 0.);
    const bool fatal = after_hp <= 0.;
    if (fatal && !death::resident_passive_fatal(world, pawn, detached, false)) return "native_passive_tick_owner";
    if (!apply_flags(flags, result)) return "mutation_unverified_passive_tick_flags";
    if (const auto value = result[sickness_flag])
        actor_sickness->SetPropertyValueInContainer(pawn, std::clamp(*value, 0, 120));
    if (const auto value = result[intox_flag])
        actor_intox->SetPropertyValueInContainer(pawn, *value);
    if (tick->severe)
    {
        // Stock Deal_DirectDamage reduces current health and leaves its regeneration ceiling alone.
        hp->SetPropertyValueInContainer(detached, after_hp);
        if (fatal)
        {
            if (!death::resident_passive_fatal(world, pawn, detached, true)) return "mutation_unverified_passive_tick_fatal";
        }
        else
        {
            delay->SetPropertyValueInContainer(pawn, recovery_delay);
            silverfish::native_guest_hurt::queue_passive_damage(world, pawn, detached, severe_damage);
        }
    }
    return hp->GetPropertyValueInContainer(detached) == after_hp ? "applied" : "mutation_unverified_passive_tick_health";
}

void silverfish::native_guest_sickness::observe_resident(U::UObject* pawn, U::UObject* detached, U::UObject* stock)
{
    static const bool enabled = resident_enabled();
    if (enabled) renew(pawn, detached, stock);
}

void silverfish::native_guest_sickness::retain_resident(std::span<U::UObject* const> pawns)
{
    static const bool enabled = resident_enabled();
    if (!enabled || !available()) return;
    for (auto& entry : entries)
        if (std::ranges::find(pawns, entry.pawn.Get()) == pawns.end()) entry = {};
}

void silverfish::native_guest_sickness::install_hooks()
{
    if (callback != Hook::ERROR_ID) return;
    sickness_routing = enabled() || resident_enabled();
    shadow_routing = shadow_enabled();
    // Default Crossroads Flayers can infect a guest through the shared GameInstance.
    crossroads_routing = shadow_routing && opt_in("SILVERFISH_COOP_NATIVE_CROSSROADS_ROSTER");
    const bool food = opt_in("SILVERFISH_COOP_NATIVE_GUEST_SAVE") && opt_in("SILVERFISH_COOP_NATIVE_GUEST_MRE");
    if (!sickness_routing && !shadow_routing && !food) return;
    callback = Hook::RegisterProcessLocalScriptFunctionPreCallback(
        redirect, {false, false, owner, STR("Redirect exact guest Sickness flag effects")});
    if (shadow_routing)
    {
        shadow_graph = U::FName{STR("ExecuteUbergraph_ShadowSphere_BP"), U::FNAME_Add};
        resolve_psy_name = U::FName{STR("Resolve_PsyAttack"), U::FNAME_Add};
        shadow_feedback_callback = Hook::RegisterProcessLocalScriptFunctionPostCallback(
            [](Iteration&, U::UObject*, U::FFrame& frame, void*) {
                slow_post(frame);
                if (shadow_feedback_frame == &frame)
                {
                    shadow_feedback_frame = nullptr;
                    shadow_feedback_pawn = U::FWeakObjectPtr{};
                }
            }, {false, false, owner, STR("Close the exact guest ShadowSphere feedback scope")});
    }
}

void silverfish::native_guest_sickness::uninstall_hooks()
{
    if (callback != Hook::ERROR_ID) Hook::UnregisterCallback(callback);
    if (shadow_feedback_callback != Hook::ERROR_ID) Hook::UnregisterCallback(shadow_feedback_callback);
    callback = Hook::ERROR_ID;
    shadow_feedback_callback = Hook::ERROR_ID;
    shadow_feedback_frame = nullptr;
    shadow_feedback_pawn = U::FWeakObjectPtr{};
    retire_local_tick();
    schema_bound = false;
    schema = {};
    entries = {};
}

void silverfish::native_guest_sickness::clear_scope()
{
    generation.fetch_add(1, std::memory_order_release);
}

void silverfish::native_guest_sickness::register_lua(RC::LuaMadeSimple::Lua& lua)
{
    if (!enabled() && !shadow_enabled()) return;
    clear_scope();
    lua.register_function("SilverfishSetNativeGuestSickness", set_scope);
    lua.register_function("SilverfishReadNativeGuestSickness", read);
    lua.register_function("SilverfishClearNativeGuestSickness", clear);
    if (shadow_enabled()) lua.register_function("SilverfishIsNativeShadowFeedbackTarget", is_shadow_feedback);
    if (enabled() && fixtures()) lua.register_function("SilverfishProbeNativeGuestSickness", probe);
}

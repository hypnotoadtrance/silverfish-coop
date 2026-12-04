#include "stock_reputation.hpp"

#include "guest_join.hpp"
#include "host_resume.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <bitset>
#include <exception>
#include <memory>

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

namespace reputation = silverfish::stock_reputation;

namespace
{
    namespace U = RC::Unreal;
    constexpr auto stock_save = STR("/Game/Classes/Global/SaveGame_BP.SaveGame_BP_C");
    constexpr int dense_limit = 1024;
    constexpr int sparse_limit = 4096;
    constexpr std::string_view bad_schema = "stock_reputation_flags_schema_unavailable";

    bool qualified(U::UObject* save)
    {
        constexpr auto excluded = static_cast<U::EObjectFlags>(U::RF_ClassDefaultObject | U::RF_ArchetypeObject |
            U::RF_BeginDestroyed | U::RF_FinishDestroyed);
        if (!U::IsInGameThreadRaw() || !save || save->IsUnreachable() || save->HasAnyFlags(excluded)) return false;
        static thread_local U::FWeakObjectPtr expected;
        if (!expected.Get())
            expected = U::UObjectGlobals::StaticFindObject<U::UClass*>(nullptr, nullptr, stock_save);
        return expected.Get() && save->GetClassPrivate() == expected.Get();
    }

    struct StoredFlag
    {
        U::FName key;
        reputation::Flag value;
    };

    struct DestroyValue
    {
        U::FProperty* property;
        void operator()(void* value) const { property->DestroyAndFreeValue(value); }
    };

    using ScopedValue = std::unique_ptr<void, DestroyValue>;

    class Flags
    {
        U::FNameProperty* key{};
        U::FIntProperty* value{};
        U::FScriptMapLayout layout{};

        auto hash() const { return [&](const void* entry) { return key->GetValueTypeHash(entry); }; }
        auto same() const { return [&](const void* left, const void* right) { return key->Identical(left, right); }; }

    public:
        U::FMapProperty* property{};
        U::FScriptMap* live{};

        bool bind(U::UObject* save)
        {
            if (!qualified(save)) return false;
            property = U::CastField<U::FMapProperty>(save->GetPropertyByNameInChain(STR("Flags")));
            key = property ? U::CastField<U::FNameProperty>(property->GetKeyProp()) : nullptr;
            value = property ? U::CastField<U::FIntProperty>(property->GetValueProp()) : nullptr;
            if (!property || !key || !value || property->GetArrayDim() != 1 || key->GetArrayDim() != 1 ||
                value->GetArrayDim() != 1 || key->GetSize() != sizeof(U::FName) ||
                value->GetSize() != sizeof(std::int32_t) || key->GetOffset_Internal() != 0 ||
                !key->HasAnyPropertyFlags(U::CPF_HasGetValueTypeHash)) return false;
            layout = U::FScriptMap::GetScriptLayout(key->GetSize(), key->GetMinAlignment(),
                value->GetSize(), value->GetMinAlignment());
            if (layout.ValueOffset != value->GetOffset_Internal()) return false;
            live = property->ContainerPtrToValuePtr<U::FScriptMap>(save);
            return live && bounded(*live);
        }

        static bool bounded(const U::FScriptMap& rows)
        {
            return rows.Num() >= 0 && rows.Num() <= dense_limit &&
                rows.GetMaxIndex() >= rows.Num() && rows.GetMaxIndex() <= sparse_limit;
        }

        std::optional<std::vector<StoredFlag>> read(const U::FScriptMap& rows) const
        {
            if (!bounded(rows)) return {};
            std::vector<StoredFlag> result;
            for (int index = 0; index < rows.GetMaxIndex(); ++index)
            {
                if (!rows.IsValidIndex(index)) continue;
                const auto* slot = rows.GetData(index, layout);
                if (!slot) return {};
                const auto name = key->GetPropertyValue(slot);
                const auto text = name.ToString();
                if (!std::wstring_view{text}.starts_with(STR("Rep_"))) continue;
                auto label = RC::to_utf8_string(text);
                if (name.IsNone() || !reputation::valid_flag_name(label) || result.size() >= reputation::max_flags)
                    return {};
                result.push_back({name, {std::move(label), value->GetPropertyValueInContainer(slot)}});
            }
            std::ranges::sort(result, {}, [](const StoredFlag& row) -> const std::string& { return row.value.name; });
            if (std::ranges::adjacent_find(result, [](const StoredFlag& a, const StoredFlag& b) {
                return a.value.name == b.value.name;
            }) != result.end()) return {};
            return result;
        }

        void remove(U::FScriptMap& rows, const U::FName& name) const
        {
            const auto index = rows.FindPairIndex(&name, layout, hash(), same());
            if (index != U::INDEX_NONE) rows.RemoveAt(index, layout);
        }

        bool write(U::FScriptMap& rows, const StoredFlag& row) const
        {
            auto* found = rows.FindOrAdd(&row.key, layout, hash(), same(), [&](void* new_key, void* new_value) {
                key->InitializeValue(new_key);
                value->InitializeValue(new_value);
                key->SetPropertyValue(new_key, row.key);
            });
            if (!found) return false;
            value->SetPropertyValue(found, row.value.points);
            return true;
        }

        ScopedValue copy(const U::FScriptMap* source) const
        {
            ScopedValue result{property->AllocateAndInitializeValue(), {property}};
            if (result) property->CopyCompleteValue(result.get(), source);
            return result;
        }
    };

    std::optional<std::vector<StoredFlag>> parse(std::span<const reputation::Flag> input)
    {
        if (input.size() > reputation::max_flags ||
            !std::ranges::all_of(input, [](const auto& row) { return reputation::valid_flag_name(row.name); })) return {};
        std::vector<StoredFlag> result;
        result.reserve(input.size());
        for (const auto& row : input)
        {
            const auto text = RC::to_wstring(row.name);
            if (RC::to_utf8_string(text) != row.name) return {};
            const U::FName name{text.c_str(), U::FNAME_Add};
            if (name.IsNone() || std::ranges::find(result, name, &StoredFlag::key) != result.end()) return {};
            auto canonical = RC::to_utf8_string(name.ToString());
            if (!reputation::valid_flag_name(canonical)) return {};
            result.push_back({name, {std::move(canonical), row.points}});
        }
        std::ranges::sort(result, {}, [](const StoredFlag& row) -> const std::string& { return row.value.name; });
        return result;
    }

    bool equal(std::span<const StoredFlag> left, std::span<const StoredFlag> right)
    {
        return std::ranges::equal(left, right, [](const StoredFlag& a, const StoredFlag& b) {
            return a.key == b.key && a.value == b.value;
        });
    }

    reputation::ApplyResult refused(std::string_view reason)
    {
        return {reputation::Outcome::refused, reason};
    }
}

bool reputation::valid_flag_name(std::string_view name)
{
    return name.size() > 4 && name.size() <= max_name_bytes && name.starts_with("Rep_") &&
        std::ranges::all_of(name.substr(4), [](unsigned char character) {
            return character >= 32 && character != 127;
        });
}

std::optional<reputation::Snapshot> reputation::read_flags(U::UObject* save)
{
    try
    {
        Flags flags;
        if (!flags.bind(save)) return {};
        auto rows = flags.read(*flags.live);
        if (!rows) return {};
        Snapshot result;
        result.reserve(rows->size());
        for (auto& row : *rows) result.push_back(std::move(row.value));
        return result;
    }
    catch (const std::exception&) { return {}; }
}

reputation::ApplyResult reputation::apply_flags(U::UObject* save, std::span<const Flag> complete)
{
    try
    {
        Flags flags;
        if (!flags.bind(save)) return refused(bad_schema);
        const auto input = parse(complete);
        if (!input) return refused("stock_reputation_invalid_snapshot");
        const auto previous = flags.read(*flags.live);
        if (!previous) return refused("stock_reputation_previous_flags_unavailable");
        if (equal(*previous, *input)) return {Outcome::unchanged, {}};
        if (flags.live->Num() - static_cast<int>(previous->size()) + static_cast<int>(input->size()) > dense_limit)
            return refused("stock_reputation_flag_capacity");

        // Stage a deep copy and edit only known reputation keys. No stock callback runs during the commit.
        const auto before = flags.copy(flags.live);
        const auto replacement = flags.copy(flags.live);
        if (!before || !replacement) return refused("stock_reputation_flag_snapshot_unavailable");
        auto& staged = *static_cast<U::FScriptMap*>(replacement.get());
        for (const auto& row : *previous)
            if (std::ranges::find(*input, row.key, &StoredFlag::key) == input->end()) flags.remove(staged, row.key);
        for (const auto& row : *input)
            if (!flags.write(staged, row)) return refused("stock_reputation_flag_stage_failed");
        const auto verified = flags.read(staged);
        auto& property = *flags.property;
        if (!verified || !equal(*verified, *input) || !property.Identical(flags.live, before.get()))
            return refused("stock_reputation_flag_stage_unverified");

        try
        {
            property.CopyCompleteValue(flags.live, replacement.get());
            if (property.Identical(flags.live, replacement.get())) return {Outcome::applied, {}};
        }
        catch (const std::exception&) {}

        try
        {
            if (!property.Identical(flags.live, before.get())) property.CopyCompleteValue(flags.live, before.get());
            if (property.Identical(flags.live, before.get())) return refused("stock_reputation_flags_rolled_back");
        }
        catch (const std::exception&) {}
        return {Outcome::unverified, "mutation_unverified_stock_reputation_flags"};
    }
    catch (const std::exception&) { return refused("stock_reputation_flag_preflight_failed"); }
}

namespace
{
    namespace Hook = U::Hook;
    namespace guest = silverfish::native_guest_join;
    namespace host = silverfish::native_host_resume;
    using Iteration = Hook::TCallbackIterationData<void>;

    constexpr auto instance_class = STR("/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C");
    constexpr auto player_class = STR("/Game/Classes/Player/Player_FP.Player_FP_C");
    constexpr auto bonus_method = STR("/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C:Add_RepBonus");
    constexpr auto disguise_method = STR("/Game/Classes/Player/Player_FP.Player_FP_C:Configure_Disguise");
    constexpr auto item_class = STR("/Game/Classes/Items/Item_Master_BP.Item_Master_BP_C");
    constexpr auto item_struct = STR("/Game/Classes/Libraries/Structs/InventoryItem_Struct.InventoryItem_Struct");
    constexpr auto helmet_class = STR("/Game/Classes/Armor_Items/Item_HelmetMaster_BP.Item_HelmetMaster_BP_C");
    constexpr auto item_type_name = STR("Item_Class_3_2813641E42AA35FC0693029E4EE49F81");
    constexpr auto faction_count = 256;

    std::atomic<bool> installed{};
    std::array<Hook::GlobalCallbackId, 2> hooks{Hook::ERROR_ID, Hook::ERROR_ID};

    template <typename T>
    T* find(const U::TCHAR* path)
    {
        return U::UObjectGlobals::StaticFindObject<T*>(nullptr, nullptr, path);
    }

    bool live(U::UObject* object)
    {
        constexpr auto invalid = static_cast<U::EObjectFlags>(U::RF_BeginDestroyed | U::RF_FinishDestroyed);
        return object && !object->HasAnyFlags(invalid) && !object->IsUnreachable();
    }

    bool exact(U::UObject* object, const U::TCHAR* path)
    {
        auto* type = find<U::UClass>(path);
        return live(object) && type && object->GetClassPrivate() == type &&
            !object->HasAnyFlags(static_cast<U::EObjectFlags>(U::RF_ClassDefaultObject | U::RF_ArchetypeObject));
    }

    template <typename T>
    T* member(U::UObject* object, const U::TCHAR* name)
    {
        auto* property = object ? U::CastField<T>(object->GetPropertyByNameInChain(name)) : nullptr;
        return property && property->GetArrayDim() == 1 ? property : nullptr;
    }

    template <typename T>
    T* parameter(U::UFunction* function, const U::TCHAR* name, int offset, bool output)
    {
        auto* property = member<T>(function, name);
        return property && property->GetOffset_Internal() == offset && property->HasAnyPropertyFlags(U::CPF_Parm) &&
            property->HasAnyPropertyFlags(U::CPF_OutParm) == output &&
            !property->HasAnyPropertyFlags(U::CPF_ReturnParm) ? property : nullptr;
    }

    U::UObject* object(U::UObject* owner, const U::TCHAR* name)
    {
        auto* property = live(owner) ? member<U::FObjectProperty>(owner, name) : nullptr;
        return property ? property->GetObjectPropertyValue(property->ContainerPtrToValuePtr<void>(owner)) : nullptr;
    }

    U::UFunction* exact_script(U::UObject* receiver, const U::TCHAR* path, int parameters, int bytes)
    {
        auto* function = find<U::UFunction>(path);
        return live(receiver) && live(function) && function->GetOuterPrivate() == receiver->GetClassPrivate() &&
            receiver->GetFunctionByNameInChain(function->GetFName()) == function && !function->GetReturnProperty() &&
            function->GetNumParms() == parameters && function->GetParmsSize() == bytes &&
            !function->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) ? function : nullptr;
    }

    struct BonusSchema
    {
        U::FWeakObjectPtr function;
        U::FIntProperty* base{};
        U::FByteProperty* faction{};
        U::FIntProperty* output{};

        bool bind(U::UObject* instance)
        {
            auto* method = exact_script(instance, bonus_method, 3, 12);
            base = parameter<U::FIntProperty>(method, STR("Rep"), 0, false);
            faction = parameter<U::FByteProperty>(method, STR("Faction"), 4, true);
            output = parameter<U::FIntProperty>(method, STR("Output"), 8, true);
            if (!base || !faction || !output || !faction->GetEnum() ||
                !faction->HasAnyPropertyFlags(U::CPF_ReferenceParm)) return false;
            function = method;
            return true;
        }

        std::int32_t read(U::UObject* instance, std::uint8_t id) const
        {
            alignas(std::int32_t) std::array<std::byte, 12> arguments{};
            base->SetPropertyValueInContainer(arguments.data(), 0);
            faction->SetPropertyValueInContainer(arguments.data(), id);
            instance->ProcessEvent(static_cast<U::UFunction*>(function.Get()), arguments.data());
            return output->GetPropertyValueInContainer(arguments.data());
        }
    };

    U::UObject* canonical_instance(U::UWorld* world, U::UObject* save)
    {
        auto* instance = object(world, STR("OwningGameInstance"));
        return exact(instance, instance_class) && qualified(save) &&
            object(instance, STR("SaveSlot_Ref")) == save ? instance : nullptr;
    }

    std::optional<std::vector<std::uint8_t>> bonus_factions(U::UObject* save, const BonusSchema& method)
    {
        auto* row = member<U::FStructProperty>(save, STR("PlayerHelmet"));
        auto* item = find<U::UScriptStruct>(item_struct);
        auto* type = row && item && row->GetStruct().Get() == item ? member<U::FClassProperty>(item, item_type_name) : nullptr;
        if (!type || type->GetMetaClass().Get() != find<U::UClass>(item_class)) return {};
        auto* loaded = type->GetObjectPropertyValue(
            type->ContainerPtrToValuePtr<void>(row->ContainerPtrToValuePtr<void>(save)));
        if (!loaded) return std::vector<std::uint8_t>{};
        auto* equipped = U::Cast<U::UClass>(loaded);
        auto* helmet = find<U::UClass>(helmet_class);
        if (!helmet || !live(equipped) || !equipped->IsChildOf(helmet)) return {};

        auto* defaults = equipped->GetClassDefaultObject().Get();
        auto* map = live(defaults) && defaults->GetClassPrivate() == equipped &&
            defaults->HasAnyFlags(U::RF_ClassDefaultObject) ? member<U::FMapProperty>(defaults, STR("RepBonus")) : nullptr;
        auto* key = map ? U::CastField<U::FByteProperty>(map->GetKeyProp()) : nullptr;
        auto* value = map ? U::CastField<U::FIntProperty>(map->GetValueProp()) : nullptr;
        if (!key || !value || key->GetEnum().Get() != method.faction->GetEnum().Get() ||
            key->GetArrayDim() != 1 || value->GetArrayDim() != 1 || key->GetOffset_Internal() ||
            key->GetSize() != sizeof(std::uint8_t) || value->GetSize() != sizeof(std::int32_t)) return {};
        const auto layout = U::FScriptMap::GetScriptLayout(key->GetSize(), key->GetMinAlignment(),
            value->GetSize(), value->GetMinAlignment());
        const auto* rows = map->ContainerPtrToValuePtr<U::FScriptMap>(defaults);
        if (value->GetOffset_Internal() != layout.ValueOffset || !rows || rows->Num() < 0 ||
            rows->Num() > static_cast<int>(reputation::max_bonuses) || rows->GetMaxIndex() < rows->Num() ||
            rows->GetMaxIndex() > faction_count) return {};
        std::vector<std::uint8_t> result;
        result.reserve(rows->Num());
        for (int index = 0; index < rows->GetMaxIndex(); ++index)
            if (rows->IsValidIndex(index))
                result.push_back(key->GetPropertyValue(rows->GetData(index, layout)));
        std::ranges::sort(result);
        if (std::ranges::adjacent_find(result) != result.end()) return {};
        return result;
    }

    struct GuestView
    {
        U::FWeakObjectPtr world, pawn, save, instance, controller, driver, connection;
        std::string session, visit, map, scope;
        BonusSchema schema;
        std::array<std::int32_t, faction_count> points{};
        bool refresh_pending{};

        bool current(U::UObject* receiver) const
        {
            auto* w = static_cast<U::UWorld*>(world.Get());
            auto* p = pawn.Get();
            auto* s = save.Get();
            auto* c = controller.Get();
            auto* net = driver.Get();
            auto* server = connection.Get();
            return w && p && s && c && receiver == instance.Get() && live(net) && live(server) &&
                guest::ordinary_visit_matches(w, session, visit, map, scope) &&
                object(w, STR("OwningGameInstance")) == receiver && object(w, STR("NetDriver")) == net &&
                object(net, STR("ServerConnection")) == server && object(server, STR("Driver")) == net &&
                object(c, STR("Pawn")) == p && object(p, STR("Controller")) == c &&
                object(receiver, STR("SaveSlot_Ref")) == s && object(p, STR("Save")) == s;
        }
    };

    thread_local std::optional<GuestView> projected;

    std::optional<GuestView> prepare_guest_view(U::UWorld* world, U::UObject* pawn, U::UObject* save,
        std::string_view session, std::string_view visit, std::string_view map, std::string_view scope,
        std::span<const reputation::Bonus> bonus)
    {
        if (bonus.size() > reputation::max_bonuses || !installed.load(std::memory_order_acquire) ||
            !guest::ordinary_visit_matches(world, session, visit, map, scope)) return {};
        const auto seat = guest::clock_seat(world, visit, map);
        auto* instance = canonical_instance(world, save);
        if (!seat || seat->pawn != pawn || seat->save != save || !instance || !exact(pawn, player_class) ||
            object(pawn, STR("As Game Instance FP")) != instance) return {};
        GuestView next{world, pawn, save, instance, seat->controller, seat->driver, seat->connection,
            std::string{session}, std::string{visit}, std::string{map}, std::string{scope}};
        if (!next.schema.bind(instance)) return {};
        std::bitset<faction_count> seen;
        for (const auto& row : bonus)
        {
            if (seen.test(row.faction)) return {};
            seen.set(row.faction);
            next.points[row.faction] = row.points;
        }
        return next.current(instance) ? std::optional{std::move(next)} : std::nullopt;
    }

    std::int32_t total(std::int32_t original, std::int32_t bonus)
    {
        return std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(original) + static_cast<std::uint32_t>(bonus));
    }

    void post_event(Iteration& call, U::UObject* instance, U::UFunction* function, void* parameters)
    {
        if (!projected || !parameters || projected->schema.function.Get() != function || !U::IsInGameThreadRaw() ||
            !installed.load(std::memory_order_acquire) || call.OriginalFunctionCallPrevented() ||
            !projected->current(instance)) return;
        const auto& abi = projected->schema;
        const auto faction = abi.faction->GetPropertyValueInContainer(parameters);
        const auto original = abi.base->GetPropertyValueInContainer(parameters);
        abi.output->SetPropertyValueInContainer(parameters, total(original, projected->points[faction]));
    }

    void post_script(Iteration& call, U::UObject* instance, U::FFrame& frame, void*)
    {
        if (!projected || projected->schema.function.Get() != frame.Node() || !U::IsInGameThreadRaw() ||
            !installed.load(std::memory_order_acquire) || frame.Object() != instance || !frame.Locals() ||
            call.OriginalFunctionCallPrevented() || !projected->current(instance)) return;
        const auto& abi = projected->schema;
        void* faction{};
        void* output{};
        auto* parcel = frame.OutParms();
        for (int remaining = 3; parcel && remaining > 0; --remaining, parcel = parcel->NextOutParm)
        {
            auto** target = parcel->Property == abi.faction ? &faction : parcel->Property == abi.output ? &output : nullptr;
            if (!target || *target || !parcel->PropAddr) return;
            *target = parcel->PropAddr;
        }
        if (parcel || !faction || !output || faction == output ||
            reinterpret_cast<std::uintptr_t>(output) % alignof(std::int32_t)) return;
        const auto id = abi.faction->GetPropertyValue(faction);
        const auto original = abi.base->GetPropertyValueInContainer(frame.Locals());
        abi.output->SetPropertyValue(output, total(original, projected->points[id]));
    }
}

std::optional<reputation::Bonuses> reputation::read_bonuses(U::UWorld* world, U::UObject* save)
{
    try
    {
        if (!U::IsInGameThreadRaw() || !live(world) || !host::ordinary_active()) return {};
        auto* instance = canonical_instance(world, save);
        auto* driver = object(world, STR("NetDriver"));
        if (!instance || !live(driver) || object(driver, STR("World")) != world ||
            !member<U::FObjectProperty>(driver, STR("ServerConnection")) || object(driver, STR("ServerConnection")))
            return {};
        BonusSchema method;
        if (!method.bind(instance)) return {};
        const auto ids = bonus_factions(save, method);
        if (!ids) return {};
        Bonuses result;
        result.reserve(ids->size());
        for (const auto id : *ids)
        {
            if (canonical_instance(world, save) != instance || !method.function.Get()) return {};
            result.push_back({id, method.read(instance, id)});
        }
        return canonical_instance(world, save) == instance ? std::optional{std::move(result)} : std::nullopt;
    }
    catch (const std::exception&) { return {}; }
}

bool reputation::refresh_disguise(U::UWorld* world, U::UObject* pawn, U::UObject* personal_save,
                                  U::UObject* canonical_save)
{
    if (!U::IsInGameThreadRaw() || !live(world) || !exact(pawn, player_class) || !qualified(personal_save) ||
        static_cast<U::AActor*>(pawn)->GetWorld() != world || object(pawn, STR("Save")) != personal_save)
        return false;
    auto* instance = canonical_instance(world, canonical_save);
    auto* configure = exact_script(pawn, disguise_method, 0, 0);
    if (!instance || !configure || object(pawn, STR("As Game Instance FP")) != instance) return false;
    const U::FWeakObjectPtr owner{pawn}, live_save{personal_save}, live_canonical{canonical_save}, current_world{world};
    try
    {
        // The stock graph reads the pawn's own gear and the GameInstance's shared approval.
        pawn->ProcessEvent(configure, nullptr);
        return owner.Get() == pawn && live_save.Get() == personal_save && live_canonical.Get() == canonical_save &&
            current_world.Get() == world && object(pawn, STR("Save")) == personal_save &&
            canonical_instance(world, canonical_save) == instance;
    }
    catch (const std::exception&) { return false; }
}

reputation::ApplyResult reputation::apply_guest(U::UWorld* world, U::UObject* pawn, U::UObject* save,
    std::string_view session, std::string_view visit, std::string_view map, std::string_view scope,
    std::span<const Flag> flags, std::span<const Bonus> bonus)
{
    std::optional<GuestView> next;
    U::UFunction* refresh{};
    try
    {
        next = prepare_guest_view(world, pawn, save, session, visit, map, scope, bonus);
        if (!next) return refused("stock_reputation_guest_scope_or_bonus_unavailable");
        refresh = exact_script(pawn, disguise_method, 0, 0);
        if (!refresh) return refused("stock_reputation_disguise_schema_unavailable");
    }
    catch (const std::exception&) { return refused("stock_reputation_guest_preflight_failed"); }

    const bool same_bonus = projected && projected->world.Get() == world && projected->pawn.Get() == pawn &&
        projected->save.Get() == save && projected->session == session && projected->visit == visit &&
        projected->map == map && projected->scope == scope && projected->points == next->points &&
        projected->schema.function.Get() == next->schema.function.Get() && projected->current(next->instance.Get());
    const auto flags_result = apply_flags(save, flags);
    if (flags_result.outcome != Outcome::applied && flags_result.outcome != Outcome::unchanged) return flags_result;

    if (!same_bonus || flags_result.outcome == Outcome::applied || (projected && projected->refresh_pending))
    {
        next->refresh_pending = true;
        projected = std::move(next);
        try
        {
            pawn->ProcessEvent(refresh, nullptr);
            if (projected && projected->pawn.Get() == pawn && projected->visit == visit &&
                projected->save.Get() == save && projected->current(projected->instance.Get()))
            {
                projected->refresh_pending = false;
                return {Outcome::applied, {}};
            }
        }
        catch (const std::exception&) {}
        return {Outcome::unverified, "mutation_unverified_stock_reputation_disguise_refresh"};
    }
    return {Outcome::unchanged, {}};
}

void reputation::install_hooks()
{
    if (installed.load(std::memory_order_acquire)) return;
    const auto owner = STR("SilverfishCoopNative");
    hooks[0] = Hook::RegisterProcessEventPostCallback(
        post_event, {false, false, owner, STR("Project the exact co-op faction approval bonus")});
    hooks[1] = Hook::RegisterProcessLocalScriptFunctionPostCallback(
        post_script, {false, false, owner, STR("Project the co-op faction approval bonus in stock graphs")});
    if (std::ranges::find(hooks, Hook::ERROR_ID) != hooks.end())
    {
        uninstall_hooks();
        return;
    }
    installed.store(true, std::memory_order_release);
}

void reputation::uninstall_hooks()
{
    installed.store(false, std::memory_order_release);
    clear_guest();
    for (auto& hook : hooks)
    {
        if (hook != Hook::ERROR_ID) Hook::UnregisterCallback(hook);
        hook = Hook::ERROR_ID;
    }
}

void reputation::clear_guest()
{
    if (U::IsInGameThreadRaw()) projected.reset();
}

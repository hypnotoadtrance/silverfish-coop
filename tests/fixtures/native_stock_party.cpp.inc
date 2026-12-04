// Included only in the private stock party recovery verification translation unit.
#include "guest_melee.hpp"
#include "host_guest_save.hpp"
#include "host_resume.hpp"
#include "loot_escrow.hpp"
#include "resident_party_view.hpp"
#include "stock_rest.hpp"
#include "stock_footsteps.hpp"
#include "weather_reflection.hpp"
#include "../tests/fixtures/native_stock_collection_witness.hpp"
#include "../tests/fixtures/native_stock_damage_witness.hpp"

#include <charconv>
#include <set>
#include <span>

#include <DynamicOutput/DynamicOutput.hpp>
#include <Unreal/Property/FEnumProperty.hpp>
#include <Unreal/Property/FTextProperty.hpp>

namespace
{
    namespace party_calls = silverfish::weather_reflection;
    namespace party_fixture = silverfish::native_resident_party_view;
    constexpr std::string_view stock_party_map = "/Game/Classes/Maps/Maps_OverWorld/Observitory_P";
    constexpr std::string_view stock_party_crossroads = "/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P";
    constexpr std::string_view stock_party_dock = "/Game/Classes/Maps/Maps_Dungeons/Tut_Dock_P";
    constexpr std::string_view stock_party_cistern = "/Game/Classes/Maps/Maps_Dungeons/Cistern_P";
    constexpr std::string_view stock_party_lab = "/Game/Classes/Maps/Maps_Dungeons/Lab_E206_P";
    constexpr std::string_view stock_party_observatory_bed = "SavePoint_BP_C_3-Observitory_P-";
    constexpr std::string_view stock_party_streamed_bed = "/Game/Classes/Maps/Maps_SafeZones/"
        "CoopRestSublevel.Shop_ScavBar_P:PersistentLevel.SavePoint_BP_C_1";
    constexpr auto stock_party_pawn = STR("/Game/Classes/Player/Player_FP.Player_FP_C");
    constexpr auto stock_party_save = silverfish::fixture::stock_collection_witness::stock_save_class;

    bool stock_party_fixture_enabled()
    {
        return zone_fixture_enabled() && (enabled(L"SILVERFISH_COOP_NATIVE_PARTY_RECOVERY_PROOF") ||
            enabled(L"SILVERFISH_COOP_NATIVE_STOCK_SCRIPTED_TRAVEL_PROOF"));
    }

    bool stock_party_wipe_travel_fixture_enabled()
    {
        return enabled(L"SILVERFISH_COOP_NATIVE_PARTY_WIPE_PROOF") &&
            enabled(L"SILVERFISH_COOP_NATIVE_PARTY_WIPE_TRAVEL_PROOF");
    }

    template <typename Property>
    Property* stock_party_input(U::UFunction* function, const U::TCHAR* name, int offset, int size)
    {
        auto* property = field<Property>(function, name);
        return property && property->GetArrayDim() == 1 && property->GetOffset_Internal() == offset &&
            property->GetSize() == size && property->HasAnyPropertyFlags(U::CPF_Parm) &&
            !property->HasAnyPropertyFlags(U::CPF_OutParm | U::CPF_ReturnParm) ? property : nullptr;
    }

    U::UFunction* stock_party_script(U::UObject* pawn, const U::TCHAR* path, int count, int size)
    {
        auto* function = find<U::UFunction>(path);
        return live(pawn) && live(function) && function->GetOuterPrivate() == pawn->GetClassPrivate() &&
            pawn->GetFunctionByNameInChain(function->GetFName()) == function &&
            !function->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) && !function->GetReturnProperty() &&
            function->GetNumParms() == count && function->GetParmsSize() == size ? function : nullptr;
    }

    double stock_party_distance(U::AActor* first, U::AActor* second)
    {
        const auto a = first->K2_GetActorLocation();
        const auto b = second->K2_GetActorLocation();
        return std::hypot(a.X() - b.X(), a.Y() - b.Y(), a.Z() - b.Z());
    }

    bool stock_party_approach(U::AActor* actor, U::AActor* anchor, bool reposition = false)
    {
        const auto initial_distance = stock_party_distance(actor, anchor);
        if (!reposition && initial_distance >= 65. && initial_distance <= 185.) return true;
#ifdef SILVERFISH_PRIVATE_STOCK_CRATE
        const auto center = anchor->K2_GetActorLocation();
        const auto origin = actor->K2_GetActorLocation();
        const auto facing = actor->K2_GetActorRotation();
        auto* capsule = object_field(actor, STR("CapsuleComponent"));
        party_calls::Call height{capsule, STR("/Script/Engine.CapsuleComponent:GetScaledCapsuleHalfHeight"), 1, 4};
        auto* half = height.param<U::FFloatProperty>(STR("ReturnValue"), 0, 4, true);
        CrateFixtureFloor floor;
        if (!exact(capsule, STR("/Script/Engine.CapsuleComponent")) || capsule->GetOuterPrivate() != actor ||
            !half || !floor.qualified()) return false;
        height.invoke(capsule);
        const auto elevation = half->GetPropertyValueInContainer(height.data.data());
        if (!std::isfinite(elevation) || elevation < 20. || elevation > 120.) return false;
        constexpr std::array offsets{std::array{0., -115.}, std::array{115., 0.}, std::array{0., 115.},
            std::array{-115., 0.}, std::array{90., -90.}, std::array{90., 90.}, std::array{-90., 90.},
            std::array{-90., -90.}};
        for (const auto& offset : offsets)
        {
            const auto x = center.X() + offset[0], y = center.Y() + offset[1];
            const auto ground = floor.ground(actor, anchor, anchor, x, y, center.Z() + 65., center.Z() - 200.);
            if (!ground) continue;
            const auto z = *ground + elevation + 2.;
            if (std::abs(z - center.Z()) <= 55. && actor->K2_TeleportTo(U::FVector{x, y, z}, facing) &&
                stock_party_distance(actor, anchor) <= 185.) return true;
        }
        (void)actor->K2_TeleportTo(origin, facing);
#endif
        return false;
    }

    bool stock_party_damage(U::AActor* pawn, U::AActor* host, double amount)
    {
        auto* function = stock_party_script(pawn, STR("/Game/Classes/Player/Player_FP.Player_FP_C:Deal_DirectDamage"), 4, 0x21);
        auto* damage = stock_party_input<U::FDoubleProperty>(function, STR("Damage"), 0, 8);
        auto* instigator = stock_party_input<U::FObjectProperty>(function, STR("Instagator"), 8, 8);
        auto* message = stock_party_input<U::FTextProperty>(function, STR("BackUp_DeathMessage"), 0x10, 0x10);
        auto* cancel = stock_party_input<U::FBoolProperty>(function, STR("ForceScopeCancel"), 0x20, 1);
        if (!damage || !instigator || !message || !cancel ||
            instigator->GetPropertyClass().Get() != find<U::UClass>(STR("/Script/Engine.Actor"))) return false;

        alignas(16) std::array<std::byte, 0x28> arguments{};
        message->InitializeValue_InContainer(arguments.data());
        const auto release = [message](std::byte* storage) { message->DestroyValue_InContainer(storage); };
        const std::unique_ptr<std::byte, decltype(release)> message_lifetime{arguments.data(), release};
        damage->SetPropertyValueInContainer(arguments.data(), amount);
        instigator->SetObjectPropertyValue(instigator->ContainerPtrToValuePtr<void>(arguments.data()), host);
        pawn->ProcessEvent(function, arguments.data());
        return true;
    }

    bool stock_party_input_pair(U::AActor* pawn, const U::TCHAR* action_path, const U::TCHAR* start_path,
                                const U::TCHAR* finish_path)
    {
        constexpr auto input_type = STR("/Script/EnhancedInput.InputActionValue");
        auto* input = find<U::UObject>(action_path);
        auto* input_class = find<U::UClass>(STR("/Script/EnhancedInput.InputAction"));
        auto* library = find<U::UObject>(STR("/Script/EnhancedInput.Default__EnhancedInputLibrary"));
        party_calls::Call make{library, STR("/Script/EnhancedInput.EnhancedInputLibrary:MakeInputActionValueOfType"),
            5, 0x40, true};
        auto* x = make.param<U::FDoubleProperty>(STR("X"), 0, 8);
        auto* value_type = make.param<U::FEnumProperty>(STR("ValueType"), 0x18, 1);
        auto* value = make.param<U::FStructProperty>(STR("ReturnValue"), 0x20, 0x20, true);
        auto* action_type = field<U::FEnumProperty>(input, STR("ValueType"));
        auto* action_enum = action_type ? action_type->GetUnderlyingProperty() : nullptr;
        if (!live(input) || !input_class || input->GetClassPrivate() != input_class || !x || !value_type ||
            !value || value->GetStruct().Get() != find<U::UScriptStruct>(input_type) || !action_enum ||
            action_type->GetEnum().Get() != value_type->GetEnum().Get() || action_enum->GetSize() != 1 ||
            action_enum->GetUnsignedIntPropertyValue(action_type->ContainerPtrToValuePtr<void>(input)) != 0) return false;

        struct Event { U::UFunction* function; U::FStructProperty* value; U::FObjectProperty* source; };
        const auto bind = [&](const U::TCHAR* path) -> std::optional<Event> {
            auto* function = stock_party_script(pawn, path, 4, 0x30);
            auto* data = stock_party_input<U::FStructProperty>(function, STR("ActionValue"), 0, 0x20);
            auto* source = stock_party_input<U::FObjectProperty>(function, STR("SourceAction"), 0x28, 8);
            if (!data || data->GetStruct().Get() != value->GetStruct().Get() || !source ||
                source->GetPropertyClass().Get() != input_class ||
                !stock_party_input<U::FFloatProperty>(function, STR("ElapsedTime"), 0x20, 4) ||
                !stock_party_input<U::FFloatProperty>(function, STR("TriggeredTime"), 0x24, 4)) return {};
            return Event{function, data, source};
        };
        auto started = bind(start_path);
        auto completed = bind(finish_path);
        if (!started || !completed) return false;
        const U::FWeakObjectPtr lifetime{pawn};
        for (const auto& event : {*started, *completed})
        {
            alignas(16) std::array<std::byte, 0x30> args{};
            value->InitializeValue_InContainer(make.data.data());
            event.value->InitializeValue_InContainer(args.data());
            x->SetPropertyValueInContainer(make.data.data(), event.function == started->function ? 1. : 0.);
            make.invoke(library);
            event.value->CopyCompleteValue(args.data(), value->ContainerPtrToValuePtr<void>(make.data.data()));
            event.source->SetObjectPropertyValue(event.source->ContainerPtrToValuePtr<void>(args.data()), input);
            pawn->ProcessEvent(event.function, args.data());
            event.value->DestroyValue_InContainer(args.data());
            value->DestroyValue_InContainer(make.data.data());
            if (lifetime.Get() != pawn) return false;
        }
        return true;
    }

    struct StockReviveHold
    {
        U::FWeakObjectPtr world, pawn, camera;
        FixtureVector control;
        melee_fixture::StockCameraPose pose;
        std::optional<bool> camera_follows_control;
    };
    StockReviveHold stock_revive_hold;

    constexpr auto stock_party_primary = STR("/Game/Classes/Player/Player_Inputs/IA_Use_Primary.IA_Use_Primary");
    constexpr auto stock_party_primary_start =
        STR("/Game/Classes/Player/Player_FP.Player_FP_C:InpActEvt_IA_Use_Primary_K2Node_EnhancedInputActionEvent_36");
    constexpr auto stock_party_primary_finish =
        STR("/Game/Classes/Player/Player_FP.Player_FP_C:InpActEvt_IA_Use_Primary_K2Node_EnhancedInputActionEvent_37");

    struct StockPartyMagazine
    {
        U::FWeakObjectPtr weapon;
        MerchantGuid guid{};
        int rounds{};
    };

    std::optional<StockPartyMagazine> stock_party_magazine(U::AActor* pawn, U::UObject* save)
    {
        MerchantItems items;
        auto* weapon = object_field(pawn, STR("EquipedItem"));
        auto* base = find<U::UClass>(STR("/Game/Classes/Weapons/Weapon_Master_BP.Weapon_Master_BP_C"));
        auto* ammo = field<U::FIntProperty>(weapon, STR("Ammo"));
        auto* slot = field<U::FIntProperty>(save, STR("PlayerEquipIndex"));
        auto* array = items.array(save, STR("PlayerEquipment"));
        if (!items.valid() || !live(weapon) || !base || !weapon->IsA(base) || weapon->GetWorld() != pawn->GetWorld() ||
            object_field(weapon, STR("User")) != pawn || !ammo || !slot || !array) return {};
        U::FScriptArrayHelper slots(array, array->ContainerPtrToValuePtr<void>(save));
        const auto selected = slot->GetPropertyValueInContainer(save);
        if (selected < 0 || selected >= slots.Num() || slots.Num() > 64) return {};
        const auto* row = slots.GetRawPtr(selected);
        const auto guid = items.identity(row);
        const auto rounds = ammo->GetPropertyValueInContainer(weapon);
        if (guid == MerchantGuid{} || items.type(row) != weapon->GetClassPrivate() ||
            rounds < 0 || items.rounds->GetPropertyValueInContainer(row) != rounds) return {};
        return StockPartyMagazine{weapon, guid, rounds};
    }

    std::string stock_party_primary_proof(U::UWorld* world, U::AActor* pawn, U::UObject* save,
                                          std::string_view argument)
    {
        const auto magazine = stock_party_magazine(pawn, save);
        const bool downed = party_fixture::downed(world, pawn);
        if (argument == "loaded" || argument.starts_with("loaded|"))
        {
            const auto wanted = argument == "loaded" ? std::string_view{} : argument.substr(7);
            const auto expected = wanted.empty() ? std::optional<MerchantGuid>{} : stock_merchant_identity(wanted);
            if (downed || (!wanted.empty() && !expected)) return "stock_party_primary_scope_unavailable";
            if (magazine && magazine->rounds > 0 && (!expected || magazine->guid == *expected))
                return std::format("stock-party-primary-loaded\t{}\t{}\t{}", stock_merchant_identity(magazine->guid),
                    magazine->rounds, RC::to_utf8_string(magazine->weapon.Get()->GetFullName()));

            MerchantItems items;
            auto* array = items.array(save, STR("PlayerEquipment"));
            auto* selected = field<U::FIntProperty>(save, STR("PlayerEquipIndex"));
            auto* controller = object_field(pawn, STR("Controller"));
            if (!items.valid() || !array || !selected || ObjectArray(controller, STR("MenuStack")).size() != 0)
                return "stock_party_primary_loaded_gun_unavailable";
            constexpr int sidearm = 1;
            U::FScriptArrayHelper slots(array, array->ContainerPtrToValuePtr<void>(save));
            if (slots.Num() <= sidearm || slots.Num() > 64) return "stock_party_primary_loaded_gun_unavailable";
            const auto* row = slots.GetRawPtr(sidearm);
            auto* type = U::Cast<U::UClass>(items.type(row));
            auto* base = find<U::UClass>(STR("/Game/Classes/Weapons/Weapon_Master_BP.Weapon_Master_BP_C"));
            const auto id = items.identity(row);
            if (!live(type) || !base || !type->IsChildOf(base) || id == MerchantGuid{} || (expected && id != *expected) ||
                items.rounds->GetPropertyValueInContainer(row) < 1) return "stock_party_primary_loaded_gun_unavailable";
            if (selected->GetPropertyValueInContainer(save) != sidearm && !stock_melee_select(pawn, sidearm))
                return "stock_party_primary_sidearm_select_unavailable";
            return "stock_party_primary_waiting_sidearm";
        }
        if (!magazine || magazine->rounds < 1) return "stock_party_primary_loaded_gun_unavailable";
        const auto guid = stock_merchant_identity(magazine->guid);
        const bool control = argument.starts_with("control|");
        if (control) argument.remove_prefix(std::string_view{"control|"}.size());
        auto* started = find<U::UFunction>(stock_party_primary_start);
        if (!started || argument != guid || downed == control) return "stock_party_primary_scope_unavailable";

        namespace hook = U::Hook;
        unsigned seen{}, prevented{};
        const auto observer = hook::RegisterProcessEventPostCallback(
            [&](hook::TCallbackIterationData<void>& call, U::UObject* receiver, U::UFunction* function, void*) {
                if (!U::IsInGameThreadRaw() || receiver != pawn || function != started) return;
                ++seen;
                if (call.OriginalFunctionCallPrevented()) ++prevented;
            }, {false, false, STR("SilverfishCoopNative"), STR("Prove downed stock input cancellation")});
        if (observer == hook::ERROR_ID) return "stock_party_primary_observer_unavailable";
        struct RemoveObserver
        {
            hook::GlobalCallbackId observer;
            ~RemoveObserver() { hook::UnregisterCallback(observer); }
        } cleanup{observer};
        if (!stock_party_input_pair(pawn, stock_party_primary, stock_party_primary_start, stock_party_primary_finish))
            return "stock_party_primary_dispatch_unavailable";
        const auto actual = stock_party_magazine(pawn, save);
        if (seen != 1 || prevented != (downed ? 1u : 0u) || !actual || actual->weapon.Get() != magazine->weapon.Get() ||
            actual->guid != magazine->guid || actual->rounds != magazine->rounds - (control ? 1 : 0) ||
            party_fixture::downed(world, pawn) != downed)
            return std::format("stock_party_primary_result_unverified\t{}\t{}\t{}\t{}", seen, prevented,
                               magazine->rounds, actual ? actual->rounds : -1);
        return std::format("{}\t{}\t{}\t{}\t{}", downed ? "stock-party-primary-blocked" : "stock-party-primary-control",
                           guid, magazine->rounds, actual->rounds, RC::to_utf8_string(actual->weapon.Get()->GetFullName()));
    }

    constexpr auto stock_party_wipe_screen = STR("/Game/Classes/GUI/GameOver_RespawnPenalties_Widget.GameOver_RespawnPenalties_Widget_C");
    constexpr auto stock_party_wipe_continue = STR("BndEvt__GameOver_RespawnPenalties_Widget_Button_Continue_K2Node_ComponentBoundEvent_1_Pressed__DelegateSignature");
    constexpr auto stock_party_bandage = STR("/Game/Classes/Items/Item_Bandage.Item_Bandage_C");
    constexpr auto stock_party_bandage_asset = STR("/Game/Classes/Items/Item_Bandage.Item_Bandage");
    namespace wipe_test = silverfish::native_stock_rest;

    struct StockPartyWipeRules
    {
        U::FStructProperty* rules{};
        U::FBoolProperty *extraction{}, *bone_pile{}, *slot_loss{};
        U::FIntProperty* slots{};

        bool bind(U::UObject* save)
        {
            auto* type = find<U::UScriptStruct>(STR("/Game/Classes/Libraries/Structs/GameMode_Rules_Struct.GameMode_Rules_Struct"));
            rules = field<U::FStructProperty>(save, STR("GameRules"));
            extraction = field<U::FBoolProperty>(type, STR("ExtractionMode_45_FC0B60E8470417127E7367B262395F41"));
            bone_pile = field<U::FBoolProperty>(type, STR("Drop_BonePile_43_877E5A2C4F77E5E91CB0ED82EBC3738D"));
            slot_loss = field<U::FBoolProperty>(type, STR("LoseSlot_PerDeath_41_60DB8A134132D666D7FD9E9714F51A77"));
            slots = field<U::FIntProperty>(type, STR("Items_KeptOnDeath_14_9602AB054254974168B43BB0C2924307"));
            return rules && type && rules->GetStruct().Get() == type && extraction && bone_pile && slot_loss && slots;
        }

        void write(U::UObject* save, const wipe_test::RecoveryRules& value) const
        {
            auto* data = rules->ContainerPtrToValuePtr<void>(save);
            extraction->SetPropertyValueInContainer(data, value.extraction);
            bone_pile->SetPropertyValueInContainer(data, value.drop_bone_pile);
            slot_loss->SetPropertyValueInContainer(data, value.lose_slot_per_death);
            slots->SetPropertyValueInContainer(data, value.keep_slots);
        }
    };

    struct StockPartyWipeWitness
    {
        U::FWeakObjectPtr world, save;
        std::optional<wipe_test::RecoveryRules> original;
    };
    StockPartyWipeWitness stock_party_wipe_witness;

    struct WipeDamageWitness
    {
        U::FWeakObjectPtr pawn, save;
        std::array<U::FWeakObjectPtr, 5> functions;
        std::string events;
    };
    WipeDamageWitness wipe_damage_witness;

    void observe_wipe_damage(U::UObject* pawn, U::UFunction* function)
    {
        auto& witness = wipe_damage_witness;
        if (!U::IsInGameThreadRaw() || !function || pawn != witness.pawn.Get() || witness.events.size() >= 768 ||
            std::ranges::none_of(witness.functions, [=](auto& match) { return match.Get() == function; })) return;
        auto* save = witness.save.Get();
        if (!save || object_field(pawn, STR("Save")) != save) return;
        auto* hp = field<U::FDoubleProperty>(save, STR("PlayerHealth"));
        auto* fall = field<U::FDoubleProperty>(pawn, STR("FallTime"));
        if (!hp || !fall) return;
        const auto pos = static_cast<U::AActor*>(pawn)->K2_GetActorLocation();
        witness.events.append(std::format("{}:{:.3f}:{:.3f}:{:.1f};", RC::to_utf8_string(function->GetName()),
            hp->GetPropertyValueInContainer(save), fall->GetPropertyValueInContainer(pawn), pos.Z()));
    }

    void watch_wipe_damage(U::UObject* pawn, U::UObject* save)
    {
        namespace hook = U::Hook;
        using Iteration = hook::TCallbackIterationData<void>;
        static const auto event = hook::RegisterProcessEventPreCallback(
            [](const Iteration& call, U::UObject* target, U::UFunction* function, void*) {
                if (!call.OriginalFunctionCallPrevented()) observe_wipe_damage(target, function);
            }, {false, false, STR("SilverfishPrivatePartyWipe"), STR("Observe stock damage during recovery")});
        static const auto script = hook::RegisterProcessLocalScriptFunctionPreCallback(
            [](const Iteration& call, U::UObject* target, U::FFrame& frame, void*) {
                if (!call.OriginalFunctionCallPrevented()) observe_wipe_damage(target, frame.Node());
            }, {false, false, STR("SilverfishPrivatePartyWipe"), STR("Observe stock damage called from Blueprint")});
        if (event == hook::ERROR_ID || script == hook::ERROR_ID) return;
        wipe_damage_witness = {pawn, save, {
            find<U::UFunction>(STR("/Game/Classes/Player/Player_FP.Player_FP_C:OnLanded")),
            find<U::UFunction>(STR("/Game/Classes/Player/Player_FP.Player_FP_C:Calc_FallDamage")),
            find<U::UFunction>(STR("/Game/Classes/Player/Player_FP.Player_FP_C:DealDamage")),
            find<U::UFunction>(STR("/Game/Classes/Player/Player_FP.Player_FP_C:Deal_DirectDamage")),
            find<U::UFunction>(STR("/Game/Classes/Player/Player_FP.Player_FP_C:RadDamage")),
        }, {}};
    }

    struct StockPartyWipeCollection
    {
        U::FWeakObjectPtr world, save, sentinel;
    };
    std::optional<StockPartyWipeCollection> stock_party_wipe_collection;

    std::string stock_party_wipe_collect(U::UWorld* world, U::AActor* pawn, U::UObject* save, std::string_view action)
    {
        if (!party_fixture::downed(world, pawn) || stock_party_wipe_witness.world.Get() != world ||
            stock_party_wipe_witness.save.Get() != save) return "stock_party_wipe_collection_scope";
        if (action == "read")
        {
            if (!stock_party_wipe_collection || stock_party_wipe_collection->world.Get() != world ||
                stock_party_wipe_collection->save.Get() != save) return "stock_party_wipe_collection_unarmed";
            if (stock_party_wipe_collection->sentinel.Get()) return "stock_party_wipe_collection_waiting";
            stock_party_wipe_collection.reset();
            return "stock-party-wipe-collected";
        }
        if (action != "arm" || stock_party_wipe_collection) return "stock_party_wipe_collection_arguments";

        namespace collection = silverfish::fixture::stock_collection_witness;
        collection::QualifiedCollection collect;
        if (!collect) return "stock_party_wipe_collection_schema";
        U::FWeakObjectPtr sentinel;
        const auto result = collection::make_sentinel(sentinel);
        if (result == collection::SentinelResult::schema) return "stock_party_wipe_collection_schema";
        if (result != collection::SentinelResult::ready) return "stock_party_wipe_collection_sentinel";
        // This unreferenced SaveGame must die while the wipe's frozen saves remain usable.
        stock_party_wipe_collection.emplace(StockPartyWipeCollection{world, save, sentinel});
        collect.request();
        return "stock-party-wipe-collection-queued";
    }

    struct CrossMapWipeWitness
    {
        U::FWeakObjectPtr source, source_save;
        std::string scope;
        wipe_test::RecoveryRoute original, staged;
    };
    std::optional<CrossMapWipeWitness> stock_party_cross_map_witness;

    bool stock_party_wipe_seed(U::AActor* pawn, U::UObject* save, std::span<const std::string_view, 2> expected)
    {
        MerchantItems items;
        auto* backpack = items.array(save, STR("PlayerBackpack"));
        auto* storage = backpack ? U::CastField<U::FStructProperty>(backpack->GetInner()) : nullptr;
        auto* type = load_fixture_item_class(stock_party_bandage, stock_party_bandage_asset);
        auto* defaults = type ? type->GetClassDefaultObject().Get() : nullptr;
        if (!items.valid() || !storage || !defaults || defaults->GetClassPrivate() != type ||
            !defaults->HasAnyFlags(U::RF_ClassDefaultObject)) return false;
        const std::array ids{stock_merchant_identity(expected[0]), stock_merchant_identity(expected[1])};
        if (!ids[0] || !ids[1] || ids[0] == ids[1]) return false;
        U::FScriptArrayHelper rows(backpack, backpack->ContainerPtrToValuePtr<void>(save));
        const int initial = rows.Num();
        if (initial < 0 || initial + 2 > 96) return false;
        for (int index = 0; index < initial; ++index)
            if (items.identity(rows.GetRawPtr(index)) == *ids[0] || items.identity(rows.GetRawPtr(index)) == *ids[1])
                return false;

        const auto destroy = [storage](void* entry) { storage->DestroyAndFreeValue(entry); };
        std::unique_ptr<void, decltype(destroy)> item(storage->AllocateAndInitializeValue(), destroy);
        if (!item || !silverfish::loot_escrow::convert_stock_item(pawn, defaults, item.get()) || items.type(item.get()) != type ||
            !live(save) || object_field(pawn, STR("Save")) != save || rows.Num() != initial) return false;
        for (const auto& guid : ids)
        {
            std::memcpy(items.guid->ContainerPtrToValuePtr<void>(item.get()), guid->data(), sizeof(MerchantGuid));
            auto* destination = rows.GetRawPtr(rows.AddValue());
            storage->CopyCompleteValue(destination, item.get());
            if (items.identity(destination) != *guid || !storage->Identical(destination, item.get()))
            {
                rows.RemoveValues(initial, rows.Num() - initial);
                return false;
            }
        }
        return true;
    }

    std::string stock_party_wipe_travel_setup(const silverfish::native_host_resume::OrdinaryObservation& observation,
        U::UWorld* world, U::AActor* pawn, U::UObject* save, std::span<const std::string_view, 6> fields)
    {
        if (!stock_party_wipe_travel_fixture_enabled() || stock_party_cross_map_witness ||
            !observation.roster || observation.roster->guests.size() != 1)
            return "stock_party_wipe_travel_scope_unavailable";
        const auto route = wipe_test::inspect_recovery_route(observation);
        StockPartyWipeRules schema;
        if (!route || route->source != stock_party_crossroads || route->destination != stock_party_map ||
            (route->bed != stock_party_observatory_bed && route->bed != stock_party_streamed_bed) ||
            route->default_start || !schema.bind(save))
            return "stock_party_wipe_crossroads_saved_bed_unavailable";

        using namespace silverfish::native_host_guest_save;
        const auto owners = live_guests(*observation.roster, save, observation.scope);
        const auto peer = std::ranges::find(owners, fields[1], &LiveGuest::pawn_name);
        if (owners.size() != 1 || peer == owners.end() || !exact(peer->pawn, stock_party_pawn) ||
            !stock_actor(peer->pawn, world, 3) || !exact(peer->save, stock_party_save) ||
            peer->save == save || object_field(peer->pawn, STR("Save")) != peer->save)
            return "stock_party_wipe_travel_detached_owner_unavailable";
        if (party_fixture::downed(world, pawn)) return "stock_party_wipe_host_still_downed";
        if (party_fixture::downed(world, peer->pawn)) return "stock_party_wipe_guest_still_downed";
        const auto guids = fields.subspan<2>();
        if (std::set<std::string_view>(guids.begin(), guids.end()).size() != guids.size() ||
            !std::ranges::all_of(guids, [](auto id) { return stock_merchant_identity(id).has_value(); }))
            return "stock_party_wipe_travel_seed_arguments";
        if (!stock_party_wipe_seed(pawn, save, fields.subspan<2, 2>()) ||
            !stock_party_wipe_seed(peer->pawn, peer->save, fields.subspan<4, 2>()))
            return "stock_party_wipe_travel_seed_unverified";

        auto staged = *route;
        staged.rules = fields[0] == "travel-extract"
            ? wipe_test::RecoveryRules{true, true, false, 1}
            : wipe_test::RecoveryRules{false, false, false, route->rules.keep_slots};
        if (staged.rules != route->rules) schema.write(save, staged.rules);
        if (wipe_test::inspect_recovery_route(observation) != staged)
        {
            if (staged.rules != route->rules) schema.write(save, route->rules);
            return "stock_party_wipe_travel_rule_stage_unverified";
        }
        stock_party_cross_map_witness = CrossMapWipeWitness{
            world, save, std::string{observation.scope}, *route, staged};
        return std::format("stock-party-wipe-travel-staged\t{}\t{}\t{}\t{}\t{}\t{}\t{}",
            staged.source, staged.destination, staged.bed, fields[2], fields[3], fields[4], fields[5]);
    }

    std::string restore_stock_party_wipe_travel(const silverfish::native_host_resume::OrdinaryObservation& observation,
        U::UWorld* world, U::AActor* pawn, U::UObject* save, std::string_view wipe)
    {
        if (!stock_party_wipe_travel_fixture_enabled() || !stock_party_cross_map_witness ||
            !exact_token(wipe) || observation.recovery_wipe != wipe || !observation.recovery_anchor)
            return "stock_party_wipe_travel_restore_unavailable";
        const auto& witness = *stock_party_cross_map_witness;
        const auto route = wipe_test::inspect_recovery_route(observation);
        const auto& arrival = *observation.recovery_anchor;
        StockPartyWipeRules schema;
        if (!route || !schema.bind(save) || world == witness.source.Get() || observation.scope != witness.scope ||
            observation.map != witness.staged.destination || arrival.map != observation.map ||
            arrival.bed != witness.staged.bed || arrival.rules != witness.staged.rules ||
            route->source != observation.map || route->destination != observation.map ||
            route->bed != witness.staged.bed || route->rules != witness.staged.rules ||
            party_fixture::downed(world, pawn))
            return "stock_party_wipe_travel_restore_owner_changed";

        if (witness.staged.rules != witness.original.rules)
        {
            schema.write(save, witness.original.rules);
            auto expected = *route;
            expected.rules = witness.original.rules;
            if (wipe_test::inspect_recovery_route(observation) != expected)
            {
                schema.write(save, witness.staged.rules);
                return "stock_party_wipe_travel_rule_restore_unverified";
            }
        }
        stock_party_cross_map_witness.reset();
        return "stock-party-wipe-rules-restored";
    }

    std::string stock_party_wipe_setup(const Seat& seat, U::UWorld* world, U::AActor* pawn, U::UObject* save,
                                       std::string_view argument, bool host)
    {
        if (!host)
        {
            if (party_fixture::downed(world, pawn)) return "stock_party_wipe_guest_still_downed";
            const auto split = argument.find('|');
            if (split == argument.npos) return "stock_party_wipe_guest_seed_arguments";
            const std::array ids{argument.substr(0, split), argument.substr(split + 1)};
            return stock_party_wipe_seed(pawn, save, ids) ? "stock-party-wipe-guest-seeded" : "stock_party_wipe_guest_seed_unverified";
        }

        namespace host_resume = silverfish::native_host_resume;
        const auto observation = host_resume::observe_ordinary(world, std::nullopt);
        if (!observation || !observation->connection || observation->connection->pawns.empty() ||
            observation->connection->pawns.front().actor != pawn || observation->connection->pawns.front().save != save)
            return "stock_party_wipe_host_owner_unavailable";
        if (argument == "keep-slots")
        {
            const auto route = wipe_test::inspect_recovery_route(*observation);
            if (!route || !route->rules.extraction) return "stock_party_wipe_retention_unavailable";
            return std::format("stock-party-wipe-keep-slots\t{}", route->rules.keep_slots);
        }
        constexpr std::string_view restore_travel = "restore-travel|";
        if (argument.starts_with(restore_travel))
            return restore_stock_party_wipe_travel(*observation, world, pawn, save, argument.substr(restore_travel.size()));
        const bool restore = argument == "restore";
        std::array<std::string_view, 6> fields{};
        if (!restore)
        {
            for (auto& field : fields)
            {
                const auto split = argument.find('|');
                if ((split == argument.npos) != (&field == &fields.back()))
                    return "stock_party_wipe_host_seed_arguments";
                field = argument.substr(0, split);
                if (split != argument.npos) argument.remove_prefix(split + 1);
            }
            if (fields[0] == "travel" || fields[0] == "travel-extract")
                return stock_party_wipe_travel_setup(*observation, world, pawn, save, fields);
        }

        const auto anchor = wipe_test::inspect_recovery(*observation);
        StockPartyWipeRules schema;
        if (!anchor || !schema.bind(save) || (anchor->placement != "arrow" && anchor->placement != "fallback_start") ||
            anchor->bed.empty())
            return "stock_party_wipe_last_observatory_rest_unavailable";
        auto& witness = stock_party_wipe_witness;
        if (restore)
        {
            if (witness.world.Get() != world || witness.save.Get() != save || !witness.original)
                return "stock_party_wipe_restore_owner_unavailable";
            schema.write(save, *witness.original);
            const auto restored = wipe_test::inspect_recovery(*observation);
            if (!restored || restored->rules != *witness.original) return "stock_party_wipe_rule_restore_unverified";
            witness = {};
            return "stock-party-wipe-rules-restored";
        }

        const bool extraction = fields[0] == "extract";
        if (!extraction && fields[0] != "preserve") return "stock_party_wipe_host_mode_unavailable";
        auto* remote = stock_merchant_remote(seat, fields[1]);
        auto* detached = object_field(remote, STR("Save"));
        if (!remote || !live(detached) || detached == save) return "stock_party_wipe_seed_owners_unavailable";
        if (party_fixture::downed(world, pawn)) return "stock_party_wipe_host_still_downed";
        if (party_fixture::downed(world, remote)) return "stock_party_wipe_guest_still_downed";
        if (witness.original && (witness.world.Get() != world || witness.save.Get() != save))
            return "stock_party_wipe_seed_owners_changed";
        if (!stock_party_wipe_seed(pawn, save, std::span{fields}.subspan<2, 2>()) ||
            !stock_party_wipe_seed(remote, detached, std::span{fields}.subspan<4, 2>()))
            return "stock_party_wipe_host_seed_unverified";
        if (!witness.original) witness = {world, save, anchor->rules};
        const wipe_test::RecoveryRules rules{extraction, extraction, extraction, extraction ? 1 : 0};
        schema.write(save, rules);
        const auto staged = wipe_test::inspect_recovery(*observation);
        if (!staged || staged->rules != rules || staged->bed != anchor->bed || staged->actor != anchor->actor)
            return "stock_party_wipe_rule_stage_unverified";
        return std::format("stock-party-wipe-staged\t{}\t{}\t{}\t{}\t{}\t{}", fields[0], staged->actor, staged->bed,
            staged->position[0], staged->position[1], staged->position[2]);
    }

    std::optional<std::string> stock_party_wipe_selected(U::UObject* screen, const MerchantItems& items)
    {
        auto* list = items.array(screen, STR("ItemsToKeep"));
        if (!list) return {};
        U::FScriptArrayHelper rows(list, list->ContainerPtrToValuePtr<void>(screen));
        if (rows.Num() < 0 || rows.Num() > 1) return {};
        if (rows.Num() == 0) return "-";
        const auto* row = rows.GetRawPtr(0);
        const auto id = items.identity(row);
        if (id == MerchantGuid{} && !items.type(row)) return "-";
        if (id == MerchantGuid{} || items.type(row) != find<U::UClass>(stock_party_bandage)) return {};
        return stock_merchant_identity(id);
    }

    std::string stock_party_wipe_menu(const Seat& seat, unsigned action, std::string_view argument)
    {
        auto* controller = seat.controller.Get();
        ObjectArray stack(controller, STR("MenuStack"));
        if (stack.size() == 0) return "stock_party_wipe_waiting_screen";
        auto* screen = stack.size() == 1 ? stack.at(0) : nullptr;
        if (!exact(screen, stock_party_wipe_screen) || screen->GetWorld() != seat.world.Get()) return "stock_party_wipe_screen_conflict";
        static U::FWeakObjectPtr last_observed;
        const bool trace = action == 106 && last_observed.Get() != screen;
        if (trace) last_observed = screen;
        const auto phase = [trace](const U::TCHAR* name) {
            if (trace) RC::Output::send(STR("[SilverfishCoopNative] Private wipe readback {}\n"), name);
        };
        phase(STR("checking widget ownership and visibility"));
        party_calls::Call owner{screen, STR("/Script/UMG.Widget:GetOwningPlayer"), 1, sizeof(void*)};
        if (!owner.object(STR("ReturnValue"), 0, STR("/Script/Engine.PlayerController"), true) ||
            party_calls::read_bool(screen, STR("/Script/UMG.Widget:IsInViewport")) != true)
            return "stock_party_wipe_screen_unverified";
        owner.invoke(screen);
        if (owner.output(0) != controller) return "stock_party_wipe_screen_owner_changed";
        phase(STR("checking stock controls"));
        auto* button = object_field(screen, STR("Button_Continue"));
        auto* panel = object_field(screen, STR("InventoryPanel"));
        auto* manager = object_field(screen, STR("ItemManager"));
        if (!exact(button, stock_merchant_button) || !exact(panel, stock_merchant_backpack) ||
            !exact(manager, stock_merchant_manager) || object_field(manager, STR("ParentScreen")) != screen ||
            object_field(panel, STR("ItemManager")) != manager) return "stock_party_wipe_screen_widgets_unverified";
        constexpr auto enabled_path = STR("/Script/UMG.Widget:GetIsEnabled");
        const auto button_enabled = party_calls::read_bool(button, enabled_path);
        const auto panel_enabled = party_calls::read_bool(panel, enabled_path);
        const auto manager_enabled = party_calls::read_bool(manager, enabled_path);
        MerchantItems items;
        const auto chosen = items.valid() ? stock_party_wipe_selected(screen, items) : std::nullopt;
        if (!button_enabled || !panel_enabled || !manager_enabled || !chosen) return "stock_party_wipe_screen_state_unverified";
        phase(STR("stock control readback verified"));
        if (action == 106)
            return std::format("stock-party-wipe-screen\t{}\t{}\t{}\t{}\t{}", RC::to_utf8_string(screen->GetFullName()),
                *chosen, *button_enabled ? 1 : 0, *panel_enabled ? 1 : 0, *manager_enabled ? 1 : 0);
        if (!*button_enabled || !*panel_enabled || !*manager_enabled) return "stock_party_wipe_screen_disabled";
        if (argument == "continue")
        {
            auto* submit = stock_merchant_method(screen, stock_party_wipe_continue, 0, 0);
            if (!submit) return "stock_party_wipe_continue_unverified";
            screen->ProcessEvent(submit, nullptr);
            return "stock-party-wipe-continue\t" + *chosen;
        }

        const auto wanted = stock_merchant_identity(argument);
        if (!wanted || *chosen != "-") return "stock_party_wipe_keep_request_invalid";
        auto* card_type = find<U::UClass>(stock_merchant_card);
        auto* hovered = field<U::FObjectProperty>(manager, STR("HoveredCard"));
        auto* hover = stock_merchant_method(manager, STR("StartHoverCard"), 1, sizeof(void*));
        auto* unhover = stock_merchant_method(manager, STR("EndHoverCard"), 1, sizeof(void*));
        auto* move = stock_merchant_method(manager, STR("QuickMove"), 0, 0);
        const auto takes_card = [card_type](U::UFunction* method) {
            auto* parameter = field<U::FObjectProperty>(method, STR("Card"));
            return parameter && parameter->GetOffset_Internal() == 0 &&
                parameter->HasAnyPropertyFlags(U::CPF_Parm) && parameter->GetPropertyClass().Get() == card_type;
        };
        if (!card_type || !hovered || hovered->GetPropertyClass().Get() != card_type ||
            !takes_card(hover) || !takes_card(unhover) || !move) return "stock_party_wipe_keep_controls_unverified";
        if (!bool_field(manager, STR("HoldingItem"), false) || !bool_field(manager, STR("IsTakingItem"), false) ||
            !bool_field(manager, STR("IsSplittingStack"), false)) return "stock_party_wipe_keep_cursor_busy";
        ObjectArray cards(panel, STR("Cards"));
        if (cards.size() < 1 || cards.size() > 96)
            return std::format("stock_party_wipe_keep_card_count_unverified\t{}", cards.size());
        const U::FWeakObjectPtr visible{screen}, manager_identity{manager};
        const auto current = [&] {
            return visible.Get() == screen && manager_identity.Get() == manager &&
                object_field(screen, STR("ItemManager")) == manager;
        };
        for (int index = 0; index < cards.size(); ++index)
        {
            auto* card = cards.at(index);
            auto* row = field<U::FStructProperty>(card, STR("Item"));
            if (!exact(card, stock_merchant_card) || !row || row->GetStruct().Get() != items.row ||
                object_field(card, STR("InventoryWidget")) != panel || object_field(card, STR("ItemManager")) != manager) continue;
            const auto* item = row->ContainerPtrToValuePtr<void>(card);
            if (items.identity(item) != *wanted || items.type(item) != find<U::UClass>(stock_party_bandage)) continue;
            const U::FWeakObjectPtr card_identity{card};
            // Mounting the stock widget can already place a card under the cursor.
            // Enter the target card through the same hover event as normal input.
            if (object_field(manager, STR("HoveredCard")) != card) manager->ProcessEvent(hover, &card);
            if (!current() || card_identity.Get() != card || object_field(manager, STR("HoveredCard")) != card)
                return "stock_party_wipe_keep_hover_unverified";
            manager->ProcessEvent(move, nullptr);
            if (!current()) return "stock_party_wipe_keep_scope_changed";
            if (card_identity.Get() == card && object_field(manager, STR("HoveredCard")) == card)
                manager->ProcessEvent(unhover, &card);
            const auto selected = current() && bool_field(manager, STR("HoldingItem"), false)
                ? stock_party_wipe_selected(screen, items) : std::nullopt;
            return selected && *selected == argument ? "stock-party-wipe-selected\t" + *selected : "stock_party_wipe_keep_unverified";
        }
        return "stock_party_wipe_keep_card_unavailable";
    }

    std::string stock_party_wipe_state(U::AActor* pawn, U::UObject* save)
    {
        MerchantItems items;
        auto* hp = field<U::FDoubleProperty>(save, STR("PlayerHealth"));
        auto* regen = field<U::FDoubleProperty>(save, STR("PlayerRegen"));
        auto* maxhp = field<U::FDoubleProperty>(pawn, STR("MaxHealth"));
        auto* jump = field<U::FIntProperty>(pawn, STR("JumpMaxCount"));
        auto* slot_index = field<U::FIntProperty>(save, STR("PlayerEquipIndex"));
        auto* handle = object_field(pawn, STR("PhysicsHandle"));
        if (!items.valid() || !hp || !regen || !maxhp || !jump || !slot_index || !live(handle) ||
            !field<U::FObjectProperty>(handle, STR("GrabbedComponent")) || !field<U::FObjectProperty>(pawn, STR("HeldObject")) ||
            !field<U::FObjectProperty>(pawn, STR("EquipedItem")) || !field<U::FBoolProperty>(pawn, STR("Dead")) ||
            !field<U::FBoolProperty>(pawn, STR("bIsCrouched")) || !field<U::FBoolProperty>(pawn, STR("IsWeaponBlocked")) ||
            !field<U::FBoolProperty>(pawn, STR("Aiming"))) return "stock_party_wipe_state_unverified";
        std::string inventory, selected{"-"};
        std::set<MerchantGuid> seen;
        const auto append = [&](const void* row, char source, int index) {
            const auto id = items.identity(row);
            auto* type = items.type(row);
            if (!type || id == MerchantGuid{}) return !type && id == MerchantGuid{};
            if (!seen.insert(id).second || seen.size() > 96) return false;
            const auto guid = stock_merchant_identity(id);
            inventory.append(inventory.empty() ? "" : ",").push_back(source);
            inventory.append(std::to_string(index)).append(":").append(guid);
            if (source == 'E' && index == slot_index->GetPropertyValueInContainer(save)) selected = guid;
            return true;
        };
        for (const auto& [name, tag] : {std::pair{STR("PlayerBackpack"), 'B'}, std::pair{STR("PlayerEquipment"), 'E'}})
        {
            auto* property = items.array(save, name);
            if (!property) return "stock_party_wipe_state_unverified";
            U::FScriptArrayHelper rows(property, property->ContainerPtrToValuePtr<void>(save));
            if (rows.Num() < 0 || rows.Num() > 96) return "stock_party_wipe_state_unverified";
            for (int index = 0; index < rows.Num(); ++index)
                if (!append(rows.GetRawPtr(index), tag, index)) return "stock_party_wipe_state_duplicate_item";
        }
        for (const auto& [name, tag] : {std::pair{STR("PlayerArmor"), 'A'}, std::pair{STR("PlayerHelmet"), 'H'}})
        {
            auto* property = field<U::FStructProperty>(save, name);
            if (!property || property->GetStruct().Get() != items.row || !append(property->ContainerPtrToValuePtr<void>(save), tag, 0))
                return "stock_party_wipe_state_unverified";
        }
        auto* equipped = object_field(pawn, STR("EquipedItem"));
        const auto pos = pawn->K2_GetActorLocation();
        const auto& witness = wipe_damage_witness;
        const bool observed = witness.pawn.Get() == pawn && witness.save.Get() == save && !witness.events.empty();
        const auto* damage = silverfish::fixture::stock_damage::find_seat(pawn);
        return std::format("stock-party-wipe-state\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}",
            RC::to_utf8_string(pawn->GetFullName()), hp->GetPropertyValueInContainer(save), regen->GetPropertyValueInContainer(save),
            maxhp->GetPropertyValueInContainer(pawn), pos.X(), pos.Y(), pos.Z(), bool_field(pawn, STR("Dead"), false) ? 0 : 1,
            bool_field(pawn, STR("bIsCrouched"), true) ? 1 : 0, bool_field(pawn, STR("IsWeaponBlocked"), true) ? 1 : 0,
            jump->GetPropertyValueInContainer(pawn), bool_field(pawn, STR("Aiming"), true) ? 1 : 0,
            live(object_field(pawn, STR("HeldObject"))) ? 1 : 0, live(object_field(handle, STR("GrabbedComponent"))) ? 1 : 0,
            live(equipped) ? RC::to_utf8_string(equipped->GetClassPrivate()->GetPathName()) : "-", selected,
            inventory.empty() ? "-" : inventory, party_fixture::downed(pawn->GetWorld(), pawn) ? 1 : 0,
            observed ? std::string_view{witness.events} : "-",
            observed && damage ? silverfish::fixture::stock_damage::describe(*damage) : "-");
    }

    struct StockBoneWitness
    {
        U::FWeakObjectPtr pawn, world;
        U::FVector position;
        U::FRotator facing;
    };
    std::optional<StockBoneWitness> stock_bone_witness;

    std::string stock_party_bone(U::UWorld* world, U::AActor* pawn, std::string_view argument, Role role)
    {
        if (party_fixture::downed(world, pawn)) return "stock_party_bone_owner_downed";
        if (argument == "restore")
        {
            if (!stock_bone_witness || stock_bone_witness->pawn.Get() != pawn ||
                stock_bone_witness->world.Get() != world ||
                !pawn->K2_TeleportTo(stock_bone_witness->position, stock_bone_witness->facing))
                return "stock_party_bone_restore_unverified";
            stock_bone_witness.reset();
            return "stock-party-bone-restored";
        }
#ifdef SILVERFISH_PRIVATE_STOCK_CRATE
        const auto delimiter = argument.find('|');
        const auto verb = argument.substr(0, delimiter);
        if (delimiter == argument.npos || (verb != "visible" && verb != "interact"))
            return "stock_party_bone_arguments";
        argument.remove_prefix(delimiter + 1);
        FixtureVector source{};
        for (std::size_t index = 0; index < source.size(); ++index)
        {
            const auto end = argument.find('|');
            const auto text = argument.substr(0, end);
            const auto [last, error] = std::from_chars(text.data(), text.data() + text.size(), source[index]);
            if (error != std::errc{} || last != text.data() + text.size() || !std::isfinite(source[index]) ||
                std::abs(source[index]) > 1.e8 || (end == argument.npos) != (index == source.size() - 1))
                return "stock_party_bone_arguments";
            if (end != argument.npos) argument.remove_prefix(end + 1);
        }
        auto* type = find<U::UClass>(STR("/Game/Classes/Actors/BoneBag_BP.BoneBag_BP_C"));
        if (!type) return "stock_party_bone_class_waiting";
        std::vector<U::AActor*> actors;
        U::UGameplayStatics::GetAllActorsOfClass(world, type, actors);
        U::AActor* bag{};
        for (auto* actor : actors)
        {
            if (!live(actor) || actor->GetWorld() != world || actor->GetClassPrivate() != type ||
                !actor->GetActorEnableCollision()) continue;
            const auto p = actor->K2_GetActorLocation();
            if (std::hypot(p.X() - source[0], p.Y() - source[1]) > 2. || std::abs(p.Z() - source[2]) > 150.) continue;
            if (bag) return "stock_party_bone_ambiguous";
            bag = actor;
        }
        if (!bag) return "stock-party-bone-absent";
        if (verb == "visible") return "stock-party-bone-visible";
        auto* box = object_field(bag, STR("Box"));
        const auto aim = zone_fixture_vector(box, STR("/Script/Engine.SceneComponent:K2_GetComponentLocation"));
        auto* capsule = object_field(pawn, STR("CapsuleComponent"));
        CrateFixtureFloor floor;
        party_calls::Call height{capsule, STR("/Script/Engine.CapsuleComponent:GetScaledCapsuleHalfHeight"), 1, 4};
        auto* half_height = height.param<U::FFloatProperty>(STR("ReturnValue"), 0, 4, true);
        if (!aim || !exact(box, stock_box_type) || box->GetOuterPrivate() != bag || !floor.qualified() || !half_height)
            return "stock_party_bone_scope_unavailable";
        height.invoke(capsule);
        const auto half = half_height->GetPropertyValueInContainer(height.data.data());
        if (!std::isfinite(half) || half < 20. || half > 150.) return "stock_party_bone_height_unavailable";
        const auto original = pawn->K2_GetActorLocation();
        const auto facing = pawn->K2_GetActorRotation();
        constexpr std::array offsets{std::array{120., 0.}, std::array{-120., 0.}, std::array{0., 120.},
            std::array{0., -120.}, std::array{85., 85.}, std::array{-85., 85.}, std::array{85., -85.},
            std::array{-85., -85.}};
        const auto press = role == Role::host ? silverfish::stock_door_fixture::press_host
                                             : silverfish::stock_door_fixture::press;
        std::string_view pressed = "no_safe_approach";
        for (const auto& offset : offsets)
        {
            const auto x = source[0] + offset[0], y = source[1] + offset[1];
            const auto ground = floor.ground(pawn, pawn, bag, x, y, source[2] + 110., source[2] - 180.);
            if (!ground || !pawn->K2_TeleportTo(U::FVector{x, y, *ground + half + 3.}, facing)) continue;
            pressed = press(pawn, box, *aim, "SILVERFISH_COOP_NATIVE_PARTY_WIPE_PROOF");
            if (pressed != "stock_interact_pressed") continue;
            stock_bone_witness = StockBoneWitness{pawn, world, original, facing};
            return "stock-party-bone-interact";
        }
        if (!pawn->K2_TeleportTo(original, facing)) return "stock_party_bone_restore_unverified";
        return std::format("stock_party_bone_aim_waiting\trole={}\tlast_press={}",
            role == Role::host ? "host" : "guest", pressed);
#else
        return "stock_party_bone_floor_probe_not_compiled";
#endif
    }

    std::string stock_party_release_crossroads_fall(U::UWorld* world, U::AActor* local, U::AActor* victim)
    {
        constexpr auto volume_path = STR("/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P.CrossRoads_P:PersistentLevel.KillVolume_BP_C_0");
        auto* volume = U::Cast<U::AActor>(party_calls::find(volume_path));
        auto* box = object_field(volume, STR("Box"));
        if (!exact(volume, STR("/Game/Classes/Actors/KillVolume_BP.KillVolume_BP_C")) || !stock_actor(volume, world, 3) ||
            volume->GetLevel() != object_field(world, STR("PersistentLevel")) ||
            !exact(box, STR("/Script/Engine.BoxComponent")) || box->GetOuterPrivate() != volume)
            return "stock_party_fall_volume_unavailable";
        const auto point = zone_fixture_vector(box, STR("/Script/Engine.SceneComponent:K2_GetComponentLocation"));
        const auto extent = zone_fixture_vector(box, STR("/Script/Engine.BoxComponent:GetScaledBoxExtent"));
        if (!point || !extent || std::abs((*point)[2] + 22574.027039) > 1. ||
            (*extent)[2] <= 0. || (*extent)[2] > 1000. || std::min((*extent)[0], (*extent)[1]) < 1000.)
            return "stock_party_fall_volume_unavailable";
        auto* movement = object_field(victim, STR("CharacterMovement"));
        auto* helper_movement = object_field(local, STR("CharacterMovement"));
        auto* capsule = object_field(victim, STR("CapsuleComponent"));
        const auto grounded = [](U::UObject* component, U::AActor* pawn) {
            if (!exact(component, STR("/Script/Engine.CharacterMovementComponent")) || component->GetOuterPrivate() != pawn)
                return false;
            auto* mode = field<U::FByteProperty>(component, STR("MovementMode"));
            const auto value = mode ? mode->GetPropertyValueInContainer(component) : 0;
            return value == 1 || value == 2;
        };
        const auto start = victim->K2_GetActorLocation();
        const auto helper = local->K2_GetActorLocation();
        const auto top = (*point)[2] + (*extent)[2];
        const bool victim_grounded = grounded(movement, victim);
        const bool helper_grounded = grounded(helper_movement, local);
        const bool victim_downed = party_fixture::downed(world, victim);
        const bool helper_downed = party_fixture::downed(world, local);
        const bool victim_holding = live(object_field(victim, STR("HeldObject")));
        if (!victim_grounded || !helper_grounded ||
            !(start.Z() > top + 400.) || !(helper.Z() > top + 400.) ||
            victim_downed || helper_downed || victim_holding)
            return std::format("stock_party_fall_waiting_standing_floor\tguest_grounded={}\thost_grounded={}"
                "\tguest_z={:.2f}\thost_z={:.2f}\tvolume_top_z={:.2f}\tguest_downed={}\thost_downed={}\tguest_holding={}",
                victim_grounded, helper_grounded, start.Z(), helper.Z(), top, victim_downed, helper_downed, victim_holding);
        if (!exact(capsule, STR("/Script/Engine.CapsuleComponent")) || capsule->GetOuterPrivate() != victim)
            return "stock_party_fall_capsule_unavailable";
        party_calls::Call half{capsule, STR("/Script/Engine.CapsuleComponent:GetScaledCapsuleHalfHeight"), 1, sizeof(float)};
        auto* height = half.param<U::FFloatProperty>(STR("ReturnValue"), 0, sizeof(float), true);
        party_calls::Call stop{movement, STR("/Script/Engine.MovementComponent:StopMovementImmediately"), 0, 0};
        party_calls::Call falling{movement, STR("/Script/Engine.CharacterMovementComponent:SetMovementMode"), 2, 2};
        party_calls::Call notify{victim, STR("/Script/Engine.Actor:ForceNetUpdate"), 0, 0};
        if (!height || !stop.target || !notify.target || !falling.param<U::FByteProperty>(STR("NewMovementMode"), 0, 1) ||
            !falling.param<U::FByteProperty>(STR("NewCustomMode"), 1, 1)) return "stock_party_fall_movement_unavailable";
        half.invoke(capsule);
        const auto clearance = height->GetPropertyValueInContainer(half.data.data());
        if (!(clearance > 0.f && clearance <= 200.f)) return "stock_party_fall_capsule_unavailable";
        const auto facing = victim->K2_GetActorRotation();
        const U::FVector release{(*point)[0], (*point)[1], top + clearance + 120.};
        if (!victim->K2_TeleportTo(release, facing)) return "stock_party_fall_release_refused";
        const auto moved = victim->K2_GetActorLocation();
        if (!(std::hypot(moved.X()-release.X(), moved.Y()-release.Y()) <= 10. &&
            std::abs(moved.Z()-release.Z()) <= 10.))
            return victim->K2_TeleportTo(start, facing) ? "stock_party_fall_release_unverified" : "stock_party_fall_restore_unverified";
        stop.invoke(movement);
        falling.copy_at(0, std::uint8_t{3}); // Stock MOVE_Falling enters the authored Box on an engine tick.
        falling.invoke(movement);
        auto* mode = field<U::FByteProperty>(movement, STR("MovementMode"));
        if (!mode || mode->GetPropertyValueInContainer(movement) != 3)
            return victim->K2_TeleportTo(start, facing) ? "stock_party_fall_movement_unverified" : "stock_party_fall_restore_unverified";
        notify.invoke(victim);
        return std::format("stock-party-fall-released\t{}\t{}\t{:.4f}\t{:.4f}\t{:.4f}",
            RC::to_utf8_string(victim->GetFullName()), RC::to_utf8_string(volume->GetFullName()),
            moved.X(), moved.Y(), moved.Z());
    }

    std::string stock_party_landing(const Seat& seat, U::AActor* host, U::AActor* guest, U::UObject* save, bool release)
    {
        auto* movement = object_field(guest, STR("CharacterMovement"));
        auto* mode = field<U::FByteProperty>(movement, STR("MovementMode"));
        auto* health = field<U::FDoubleProperty>(save, STR("PlayerHealth"));
        auto* recovery = field<U::FDoubleProperty>(save, STR("PlayerRegen"));
        if (!exact(movement, STR("/Script/Engine.CharacterMovementComponent")) ||
            movement->GetOuterPrivate() != guest || !mode || !health || !recovery)
            return "stock_party_landing_schema";
        const auto movement_mode = mode->GetPropertyValueInContainer(movement);
        const auto current = health->GetPropertyValueInContainer(save);
        const auto buffer = recovery->GetPropertyValueInContainer(save);
        if (!std::isfinite(current) || !std::isfinite(buffer)) return "stock_party_landing_vitals";
        if (!release)
            return std::format("stock-party-landing-state\t{}\t{:.6f}\t{:.6f}\t{}",
                movement_mode, current, buffer, wipe_damage_witness.pawn.Get() == guest ? wipe_damage_witness.events : "");

        if ((movement_mode != 1 && movement_mode != 2) || live(object_field(guest, STR("HeldObject"))))
            return "stock_party_landing_waiting_grounded";
        if (current < 100.) return "stock_party_landing_health_too_low";
        const auto start = guest->K2_GetActorLocation();
        const auto facing = guest->K2_GetActorRotation();
        const auto observer = host->K2_GetActorLocation();
        CrateFixtureFloor trace;
        if (!trace.qualified()) return "stock_party_landing_trace";
        // Land on the actual open Observatory ground. No KillVolume or forced damage is involved.
        constexpr double height = 1800.;
        for (const auto& offset : {std::array{0., 0.}, std::array{225., 0.}, std::array{-225., 0.},
                                   std::array{0., 225.}, std::array{0., -225.}})
        {
            const auto x = start.X() + offset[0], y = start.Y() + offset[1];
            if (std::hypot(x - observer.X(), y - observer.Y()) < 125.) continue;
            const auto floor = trace.ground(guest, host, nullptr, x, y, start.Z() + height + 200., start.Z() - 220.);
            if (!floor || *floor > start.Z() || start.Z() - *floor > 180.) continue;
            const U::FVector above{x, y, start.Z() + height};
            if (!guest->K2_TeleportTo(above, facing)) continue;
            if (stock_party_distance(guest, host) > height - 220. && stock_fixture_publish_guest_pose(seat, guest))
            {
                watch_wipe_damage(guest, save);
                return std::format("stock-party-landing-released\t{:.6f}\t{:.6f}\t{:.1f}", current, buffer, *floor);
            }
            if (!stock_fixture_restore_guest_pose(seat, guest, start, facing))
                return "stock_party_landing_restore_failed";
        }
        return "stock_party_landing_no_open_floor";
    }

    std::string stock_party_fixture_run(const Seat& seat, const ZoneFixtureRequest& request, Role role)
    {
        auto* world = U::Cast<U::UWorld>(seat.world.Get());
        auto* local = U::Cast<U::AActor>(seat.pawn.Get());
        auto* controller = seat.controller.Get();
        auto* canonical = object_field(seat.instance.Get(), STR("SaveSlot_Ref"));
        const bool host = role == Role::host;
        const auto area = session::world_package(world);
        constexpr std::string_view travel_source_prefix = "travel-source|";
        const std::string_view requested_pawn{request.pawn};
        const bool travel_source = request.action == 101 && requested_pawn.starts_with(travel_source_prefix);
        if (travel_source && (!host || area != stock_party_map)) return "stock_party_travel_fatal_wrong_source";
        constexpr std::string_view regroup_prefix = "regroup|";
        const bool regroup = (request.action == 103 || request.action == 177) &&
            requested_pawn.starts_with(regroup_prefix);
        constexpr std::string_view landing_prefix = "landing|";
        const bool landing = (request.action == 175 || request.action == 176) && requested_pawn.starts_with(landing_prefix);
        if (landing && area != stock_party_map) return "stock_party_landing_wrong_map";
        auto owner = requested_pawn.substr(travel_source ? travel_source_prefix.size() :
            regroup ? regroup_prefix.size() : landing ? landing_prefix.size() : 0);
        if (travel_source && owner == "local") return "stock_party_travel_fatal_requires_guest";
        const bool fall = !landing && request.action >= 175 && request.action <= 177;
        if (fall && area != stock_party_crossroads) return "stock_party_fall_wrong_map";
        const bool posture = request.action == 102 || (fall && request.action == 176);
        const bool revive = request.action == 103 || (fall && request.action == 177);
        constexpr std::string_view marker_prefix = "marker|";
        const bool marker = revive && owner.starts_with(marker_prefix);
        if (marker) owner.remove_prefix(marker_prefix.size());
        const bool travel = area == stock_party_crossroads && stock_party_wipe_travel_fixture_enabled() &&
            (request.action == 101 || request.action == 102 || (request.action >= 104 && request.action <= 108));
        const bool dock_recovery = area == stock_party_dock && (posture || revive) &&
            enabled(L"SILVERFISH_COOP_NATIVE_STOCK_DOCK_COMBAT_PROOF");
        const bool scripted_recovery = (area == stock_party_cistern || area == stock_party_lab) &&
            request.action >= 101 && request.action <= 103 &&
            enabled(L"SILVERFISH_COOP_NATIVE_STOCK_SCRIPTED_TRAVEL_PROOF");
        const bool party_proof = enabled(L"SILVERFISH_COOP_NATIVE_PARTY_RECOVERY_PROOF") &&
            (area == stock_party_map || travel || fall || dock_recovery);
        if (!stock_party_fixture_enabled() || (!party_proof && !scripted_recovery) ||
            !exact(local, stock_party_pawn) || !stock_actor(local, world, host ? 3 : 2) ||
            !exact(canonical, stock_party_save) || object_field(local, STR("Save")) != canonical)
            return "stock_party_fixture_scope_unavailable";
        if (stock_revive_hold.world.Get() != world || stock_revive_hold.pawn.Get() != local)
            stock_revive_hold = {};
        namespace interact = silverfish::native_interaction_input;
        if (revive && owner == "observe-revive")
            return std::format("stock-party-revive-status\t{}", interact::resident_revive_fixture_status(local));
        if (revive && owner == "release-revive")
        {
            if (stock_revive_hold.pawn.Get() != local) return "stock_party_fixture_hold_missing";
            const auto hold = std::exchange(stock_revive_hold, {});
            const bool released = interact::inject_resident_revive_fixture(local, false);
            const bool control_restored = stock_melee_control(controller, hold.control);
            auto* camera = hold.camera.Get();
            auto* follows = field<U::FBoolProperty>(camera, STR("bUsePawnControlRotation"));
            if (follows && hold.camera_follows_control)
                follows->SetPropertyValueInContainer(camera, *hold.camera_follows_control);
            if (!melee_fixture::restore_stock_camera_pose(camera, hold.pose) || !control_restored || !released ||
                (hold.camera_follows_control && !follows))
                return "stock_party_fixture_revive_release_unverified";
            return "stock-party-revive-released";
        }

        if (travel && (request.action == 101 || request.action == 105) && (!host || !stock_party_cross_map_witness ||
                stock_party_cross_map_witness->source.Get() != world ||
                stock_party_cross_map_witness->source_save.Get() != canonical ||
                stock_party_cross_map_witness->scope != silverfish::native_save_scope::selected_id()))
            return "stock_party_wipe_travel_source_changed";

        if (request.action == 109)
        {
            if (host) return "stock_party_primary_guest_only";
            return stock_party_primary_proof(world, local, canonical, request.pawn);
        }
        if (request.action >= 104 && !fall && !landing)
        {
            if (!enabled(L"SILVERFISH_COOP_NATIVE_PARTY_WIPE_PROOF")) return "stock_party_wipe_fixture_disabled";
            if (request.action == 188 && host)
                return stock_party_wipe_collect(world, local, canonical, request.pawn);
            if (request.action == 130) return stock_party_bone(world, local, request.pawn, role);
            if (request.action == 104) return stock_party_wipe_setup(seat, world, local, canonical, request.pawn, host);
            if (request.action == 106 || request.action == 107)
                return stock_party_wipe_menu(seat, request.action, request.pawn);
        }

        auto* pawn = local;
        auto* save = canonical;
        constexpr std::string_view player_prefix = "player|";
        if (host && owner != "local")
        {
            const auto roster = session::observe_host_roster(world, area, controller, local);
            if (!roster.roster) return "stock_party_fixture_roster_unavailable";
            const auto owners = silverfish::native_host_guest_save::live_guests(
                *roster.roster, canonical, silverfish::native_save_scope::selected_id());
            const auto peer = std::ranges::find(owners, owner, &silverfish::native_host_guest_save::LiveGuest::pawn_name);
            if (peer == owners.end() || !exact(peer->pawn, stock_party_pawn) || !stock_actor(peer->pawn, world, 3) ||
                peer->save == canonical || !exact(peer->save, stock_party_save) ||
                object_field(peer->pawn, STR("Save")) != peer->save) return "stock_party_fixture_guest_save_unavailable";
            if (revive && std::ranges::any_of(owners, [&](const auto& other) {
                return other.pawn != peer->pawn && stock_party_distance(local, other.pawn) <= 250.;
            })) return "stock_party_fixture_revive_target_ambiguous";
            pawn = peer->pawn;
            save = peer->save;
        }
        else if (!host && revive && owner.starts_with(player_prefix))
        {
            const auto id = owner.substr(player_prefix.size());
            int player{};
            const auto result = std::from_chars(id.data(), id.data() + id.size(), player);
            if (result.ec != std::errc{} || result.ptr != id.data() + id.size() || player < 0)
                return "stock_party_fixture_bad_revive_id";
            const auto snapshot = session::observe(world, session::Seat::guest, area, false);
            if (!snapshot || snapshot->pawns.empty() || snapshot->pawns.front().actor != local)
                return "stock_party_fixture_guest_roster_unavailable";
            pawn = nullptr;
            for (const auto& row : snapshot->pawns)
                if (silverfish::native_stock_footsteps::player_id(world, row.actor) == player)
                {
                    if (pawn || row.actor == local) return "stock_party_fixture_revive_target_ambiguous";
                    pawn = row.actor;
                }
            if (!pawn) return "stock_party_fixture_guest_peer_unavailable";
        }
        else if (owner != "local") return "stock_party_fixture_local_only";

        if (landing)
        {
            const bool release = request.action == 175;
            if (release && (!host || pawn == local || party_fixture::downed(world, pawn) ||
                !bool_field(pawn, STR("Dead"), false) || ObjectArray(controller, STR("MenuStack")).size() != 0))
                return "stock_party_landing_wrong_release";
            return stock_party_landing(seat, local, pawn, save, release);
        }

        if (marker)
            return party_fixture::visible_casualty_marker(world, local, pawn) ?
                "stock-party-marker-visible" : "stock-party-marker-absent";

        if (request.action == 101 && host && pawn == local)
        {
            if (scripted_recovery && party_fixture::downed(world, local))
                return "stock-party-host-already-downed";
            const auto roster = session::observe_host_roster(world, area, controller, local);
            auto* health = field<U::FDoubleProperty>(canonical, STR("PlayerHealth"));
            if (!roster.roster || !health || ObjectArray(controller, STR("MenuStack")).size() != 0)
                return "stock_party_fixture_reverse_setup_unavailable";
            const auto guests = silverfish::native_host_guest_save::live_guests(
                *roster.roster, canonical, silverfish::native_save_scope::selected_id());
            if (guests.size() != 1 || party_fixture::downed(world, guests.front().pawn) ||
                party_fixture::downed(world, local) || !stock_party_approach(local, guests.front().pawn))
                return "stock_party_fixture_reverse_setup_unavailable";
            const auto before = health->GetPropertyValueInContainer(canonical);
            if (!std::isfinite(before) || before <= 0. || before > 5000. ||
                !stock_party_damage(local, local, before + 1.) || object_field(local, STR("Save")) != canonical ||
                !bool_field(local, STR("Dead"), false))
                return "stock_party_fixture_reverse_hit_unverified";
            return "stock-party-host-fatal";
        }

        if (revive && stock_revive_hold.pawn.Get()) return "stock_party_fixture_hold_busy";
        auto* health = field<U::FDoubleProperty>(save, STR("PlayerHealth"));
        auto* dead = field<U::FBoolProperty>(pawn, STR("Dead"));
        if (!health || !dead) return "stock_party_fixture_health_schema";
        const auto before = health->GetPropertyValueInContainer(save);
        if (!std::isfinite(before)) return "stock_party_fixture_health_invalid";
        const auto name = RC::to_utf8_string(pawn->GetFullName());
        if (request.action == 108) return stock_party_wipe_state(pawn, save);
        if (request.action == 105)
        {
            if (!host || pawn != local || before <= 0 || before > 5000 || party_fixture::downed(world, local) ||
                !bool_field(local, STR("Dead"), false) || ObjectArray(controller, STR("MenuStack")).size() != 0)
                return "stock_party_wipe_host_fatal_unverified";
            watch_wipe_damage(local, canonical);
            if (!silverfish::fixture::stock_damage::start(local, nullptr)) return "stock_party_wipe_damage_watch_unavailable";
            if (!stock_party_damage(local, local, before + 1.) || object_field(local, STR("Save")) != canonical ||
                !bool_field(local, STR("Dead"), false)) return "stock_party_wipe_host_fatal_unverified";
            return "stock-party-wipe-host-fatal\t" + name;
        }
        if (posture)
        {
            auto* crouch = field<U::FBoolProperty>(pawn, STR("bIsCrouched"));
            auto* weapon = field<U::FBoolProperty>(pawn, STR("IsWeaponBlocked"));
            auto* jump = field<U::FIntProperty>(pawn, STR("JumpMaxCount"));
            if (!crouch || !weapon || !jump) return "stock_party_fixture_posture_schema";
            return std::format("stock-party-posture\t{}\t{}\t{}\t{}\t{}\t{}\t{}", name, before,
                dead->GetPropertyValueInContainer(pawn) ? 1 : 0, crouch->GetPropertyValueInContainer(pawn) ? 1 : 0,
                weapon->GetPropertyValueInContainer(pawn) ? 1 : 0, jump->GetPropertyValueInContainer(pawn),
                party_fixture::downed(world, pawn) ? 1 : 0);
        }

        if ((!host && !revive) || pawn == local || dead->GetPropertyValueInContainer(pawn) ||
            ObjectArray(controller, STR("MenuStack")).size() != 0 || live(object_field(local, STR("HeldObject"))))
            return "stock_party_fixture_host_action_unavailable";
        if (fall && request.action == 175)
            return before > 0. ? stock_party_release_crossroads_fall(world, local, pawn) : "stock_party_fall_waiting_standing_floor";
        if (request.action == 101)
        {
            const auto host_hp = health->GetPropertyValueInContainer(canonical);
            const bool victim_downed = party_fixture::downed(world, pawn);
            const bool ready = std::isfinite(host_hp) && before > 0. && before <= 5000. && !victim_downed;
            if (travel_source)
            {
                // Use the staged exit positions for the stock direct hit.
                // The fixture verifies revive range after travel.
                constexpr double regroup_range = 1500.;
                const auto distance = stock_party_distance(local, pawn);
                const bool host_downed = party_fixture::downed(world, local);
                if (!ready || host_hp <= 0. || host_downed || !(distance <= regroup_range))
                {
                    const auto from = local->K2_GetActorLocation();
                    const auto to = pawn->K2_GetActorLocation();
                    return std::format("stock_party_travel_fatal_setup_unavailable\tmap={}\thost={:.2f},{:.2f},{:.2f}"
                        "\tguest={:.2f},{:.2f},{:.2f}\tdistance={:.2f}\tlimit={:.0f}\thost_hp={:.2f}\tguest_hp={:.2f}"
                        "\thost_downed={}\tguest_downed={}", area, from.X(), from.Y(), from.Z(), to.X(), to.Y(), to.Z(),
                        distance, regroup_range, host_hp, before, host_downed, victim_downed);
                }
            }
            else if (!ready || !stock_party_approach(local, pawn))
                return "stock_party_fixture_lethal_setup_unavailable";
            const U::FWeakObjectPtr pawn_identity{pawn}, save_identity{save}, host_identity{canonical};
            if (!stock_party_damage(pawn, local, before + 1.)) return "stock_party_fixture_lethal_schema";
            if (pawn_identity.Get() != pawn || save_identity.Get() != save || host_identity.Get() != canonical ||
                object_field(pawn, STR("Save")) != save || object_field(local, STR("Save")) != canonical ||
                health->GetPropertyValueInContainer(canonical) != host_hp)
                return "stock_party_fixture_lethal_ownership_changed";
            return std::format("stock-party-fatal-fired\t{}\t{}\t{}\t{}", name, before,
                health->GetPropertyValueInContainer(save), dead->GetPropertyValueInContainer(pawn) ? 1 : 0);
        }

        if (regroup)
        {
            const bool host_downed = party_fixture::downed(world, local);
            const bool guest_downed = party_fixture::downed(world, pawn);
            if (scripted_recovery ? !host_downed || guest_downed : host_downed || !guest_downed)
                return "stock_party_regroup_wrong_casualty";
            const auto distance = stock_party_distance(local, pawn);
            if (distance >= 65. && ((dock_recovery && distance <= 225.) ||
                                    (scripted_recovery && distance <= 185.)))
                return "stock-party-regrouped\t" + name;
            const auto origin = pawn->K2_GetActorLocation();
            const auto facing = pawn->K2_GetActorRotation();
            if (!stock_party_approach(pawn, local, true)) return "stock_party_regroup_floor_unavailable";
            if (!stock_fixture_publish_guest_pose(seat, pawn))
                return stock_fixture_restore_guest_pose(seat, pawn, origin, facing) ?
                    "stock_party_regroup_publish_unavailable" : "stock_party_regroup_restore_unverified";
            return "stock-party-regrouped\t" + name;
        }
        if (!revive || !party_fixture::observed_casualty(world, local, pawn) ||
            !(stock_party_distance(local, pawn) <= 225.))
            return "stock_party_fixture_revive_target_unavailable";
        auto* camera = object_field(local, STR("Camera"));
        const auto eye = zone_fixture_vector(camera, STR("/Script/Engine.SceneComponent:K2_GetComponentLocation"));
        const auto original = stock_melee_control_rotation(controller);
        if (!eye || !original || camera->GetOuterPrivate() != local) return "stock_party_fixture_revive_view_unavailable";
        auto* follows = host ? nullptr : field<U::FBoolProperty>(camera, STR("bUsePawnControlRotation"));
        if (!host && !follows) return "stock_party_fixture_revive_camera_control_unavailable";
        const auto camera_control = follows ? std::optional{follows->GetPropertyValueInContainer(camera)} : std::nullopt;
        const auto center = pawn->K2_GetActorLocation();
        const double dx = center.X() - (*eye)[0], dy = center.Y() - (*eye)[1], dz = center.Z() - (*eye)[2];
        constexpr double degrees = 180. / std::numbers::pi;
        std::string_view focus = "unavailable";
        for (const auto height : {18., 0., 35., 75.})
        {
            const FixtureVector aim{std::atan2(dz + height, std::hypot(dx, dy)) * degrees,
                std::atan2(dy, dx) * degrees, 0.};
            melee_fixture::StockCameraPose previous;
            if (!stock_melee_control(controller, aim)) return "stock_party_fixture_revive_view_unavailable";
            if (!melee_fixture::apply_stock_camera_pose(camera, controller, melee_fixture::StockCameraPose{aim, {}}, previous))
            {
                (void)stock_melee_control(controller, *original);
                return "stock_party_fixture_revive_view_unavailable";
            }
            (void)stock_melee_focus(local, pawn);
            focus = interact::probe_resident_revive_fixture(local, pawn);
            if (focus == "matched")
            {
                // Keep the guest fixture's view driven by its local controller
                // across the frame where Enhanced Input delivers the press.
                if (follows) follows->SetPropertyValueInContainer(camera, true);
                if (interact::inject_resident_revive_fixture(local, true))
                {
                    stock_revive_hold = {world, local, camera, *original, previous, camera_control};
                    return std::format("stock-party-revive-interact\t{}", owner);
                }
                if (follows) follows->SetPropertyValueInContainer(camera, *camera_control);
            }
            const bool control_restored = stock_melee_control(controller, *original);
            if (!melee_fixture::restore_stock_camera_pose(camera, previous) || !control_restored)
                return "stock_party_fixture_revive_view_restore_unverified";
            (void)stock_melee_focus(local, pawn);
        }
        return std::format("stock_party_fixture_revive_unavailable\t{}", focus);
    }
}

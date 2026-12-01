// Included only in the isolated stock zone verification translation unit.
#include "weather_reflection.hpp"
#include "guest_consumable.hpp"
#include "guest_health.hpp"
#include "transport_items.hpp"

namespace silverfish::stock_door_fixture
{
    std::string_view press(RC::Unreal::UObject*, RC::Unreal::UObject*, const std::array<double, 3>&, const char*);
}

namespace
{
    namespace cook_calls = silverfish::weather_reflection;
    constexpr auto stock_cook_flag = "SILVERFISH_COOP_NATIVE_STOCK_COOKED_MEAL_PROOF";
    constexpr std::string_view stock_cook_map = "/Game/Classes/Maps/Maps_OverWorld/Observitory_P";
    constexpr auto stock_cook_fire = STR("/Game/Classes/Maps/Maps_OverWorld/"
        "Observitory_P.Observitory_P:PersistentLevel.CampFire_02_BP_C_1");
    constexpr auto stock_cook_base = STR("/Game/Classes/Actors/CampFire_BP.CampFire_BP_C");
    constexpr auto stock_cook_widget = STR("/Game/Classes/GUI/Menu_Cook_Widget.Menu_Cook_Widget_C");
    constexpr auto stock_cook_button = STR("/Game/Classes/GUI/Menu_Cook_Widget.Menu_Cook_Widget_C:"
        "BndEvt__Menu_Cook_Widget_Button_Eat_K2Node_ComponentBoundEvent_1_Pressed__DelegateSignature");
    constexpr auto stock_cook_save = STR("/Game/Classes/Global/SaveGame_BP.SaveGame_BP_C");
    constexpr auto stock_cook_food = 55.0;
    constexpr auto stock_cook_fatigue = 50;

    bool stock_cooked_meal_fixture_enabled()
    {
        static const bool allowed = zone_fixture_enabled() && enabled(L"SILVERFISH_COOP_NATIVE_STOCK_COOKED_MEAL_PROOF");
        return allowed;
    }

    U::AActor* stock_cook_pot(U::UWorld* world)
    {
        auto* fire = find<U::UObject>(stock_cook_fire);
        auto* fire_type = find<U::UClass>(stock_cook_base);
        if (session::world_package(world) != stock_cook_map || !fire_type || !live(fire) || !fire->IsA(fire_type) ||
            !fire->HasAnyFlags(U::RF_WasLoaded) || fire->GetPathName() != stock_cook_fire ||
            !cook_calls::live_actor(fire, world)) return nullptr;
        return static_cast<U::AActor*>(fire);
    }

    struct StockCookStats
    {
        U::UObject* save{};
        U::FDoubleProperty* food{};
        U::FNameProperty* key{};
        U::FIntProperty* value{};
        U::FScriptMap* flags{};
        U::FScriptMapLayout layout{};

        static const U::FName& fatigue()
        {
            static const U::FName name{STR("Player_Fatigue"), U::FNAME_Find};
            return name;
        }

        bool bind(U::UObject* candidate)
        {
            if (!exact(candidate, stock_cook_save)) return false;
            save = candidate;
            food = field<U::FDoubleProperty>(save, STR("PlayerFood"));
            auto* map = field<U::FMapProperty>(save, STR("Flags"));
            key = map ? U::CastField<U::FNameProperty>(map->GetKeyProp()) : nullptr;
            value = map ? U::CastField<U::FIntProperty>(map->GetValueProp()) : nullptr;
            if (!food || !key || !value || key->GetArrayDim() != 1 || value->GetArrayDim() != 1 ||
                key->GetOffset_Internal() != 0 || key->GetSize() != sizeof(U::FName) || value->GetSize() != sizeof(int) ||
                !key->HasAnyPropertyFlags(U::CPF_HasGetValueTypeHash) || fatigue().IsNone()) return false;
            layout = U::FScriptMap::GetScriptLayout(key->GetSize(), key->GetMinAlignment(),
                value->GetSize(), value->GetMinAlignment());
            flags = map->ContainerPtrToValuePtr<U::FScriptMap>(save);
            return value->GetOffset_Internal() == layout.ValueOffset && flags && flags->Num() >= 0 &&
                flags->Num() <= flags->GetMaxIndex() && flags->GetMaxIndex() < 16384 &&
                std::isfinite(food->GetPropertyValueInContainer(save));
        }

        auto hash() const { return [this](const void* raw) { return key->GetValueTypeHash(raw); }; }
        auto equal() const { return [this](const void* a, const void* b) { return key->Identical(a, b); }; }

        int flag(const U::FName& name) const
        {
            const auto* slot = flags->FindValue(&name, layout, hash(), equal());
            return slot ? value->GetPropertyValue(slot) : 0;
        }

        bool seed()
        {
            const auto& name = fatigue();
            auto* slot = flags->FindOrAdd(&name, layout, hash(), equal(), [&](void* raw_key, void* raw_value) {
                key->InitializeValue(raw_key);
                key->SetPropertyValue(raw_key, name);
                value->InitializeValue(raw_value);
            });
            if (!slot) return false;
            value->SetPropertyValue(slot, stock_cook_fatigue);
            food->SetPropertyValueInContainer(save, stock_cook_food);
            return flag(name) == stock_cook_fatigue && food->GetPropertyValueInContainer(save) == stock_cook_food;
        }

        std::string read() const
        {
            static const U::FName intox{STR("Player_Intox"), U::FNAME_Find};
            return std::format("{:.6f},{},{}", food->GetPropertyValueInContainer(save), flag(fatigue()), flag(intox));
        }
    };

    U::AActor* stock_cook_remote(const Seat& seat, std::string_view name)
    {
        auto* world = static_cast<U::UWorld*>(seat.world.Get());
        auto* local = static_cast<U::AActor*>(seat.pawn.Get());
        const auto observed = session::observe_host_roster(world, stock_cook_map, seat.controller.Get(), local, 1);
        if (!observed.roster || observed.roster->guests.size() != 1) return nullptr;
        const auto& guest = observed.roster->guests.front();
        return guest.state == session::RosterMemberState::ready && guest.pawn_name == name &&
            bool_field(guest.pawn, STR("Dead"), false) ? guest.pawn : nullptr;
    }

    struct StockCookTarget
    {
        U::UObject* box;
        FixtureVector center;
    };

    std::optional<StockCookTarget> stock_cook_target(U::AActor* pot)
    {
        // The cooked pot's Box blocks Interactable independently of the visible meshes.
        auto* box = object_field(pot, STR("Box"));
        if (!exact(box, stock_box_type) || box->GetOuterPrivate() != pot) return {};
        const auto center = zone_fixture_vector(box, STR("/Script/Engine.SceneComponent:K2_GetComponentLocation"));
        if (!center) return {};
        return StockCookTarget{box, *center};
    }

    bool stock_cook_approach(const Seat& seat, U::AActor* fire, U::AActor* guest, const FixtureVector& point)
    {
#ifdef SILVERFISH_PRIVATE_STOCK_CRATE
        auto* capsule = object_field(guest, STR("CapsuleComponent"));
        cook_calls::Call height{capsule, STR("/Script/Engine.CapsuleComponent:GetScaledCapsuleHalfHeight"), 1, 4};
        auto* result = height.param<U::FFloatProperty>(STR("ReturnValue"), 0, 4, true);
        CrateFixtureFloor floor;
        if (!guest || !exact(capsule, STR("/Script/Engine.CapsuleComponent")) ||
            capsule->GetOuterPrivate() != guest || !result || !floor.qualified()) return false;
        height.invoke(capsule);
        const auto half_height = result->GetPropertyValueInContainer(height.data.data());
        if (!std::isfinite(half_height) || half_height < 20 || half_height > 150) return false;

        constexpr std::array offsets{std::array{0., -145.}, std::array{-145., 0.}, std::array{0., 145.}, std::array{145., 0.}};
        for (const auto& offset : offsets)
        {
            const double x = point[0] + offset[0], y = point[1] + offset[1];
            const auto ground = floor.ground(guest, seat.pawn.Get(), fire, x, y, point[2] + 250, point[2] - 380);
            if (!ground) continue;
            const double z = *ground + half_height + 2;
            if (std::hypot(145., z - point[2]) > 220. ||
                !guest->K2_TeleportTo(U::FVector{x, y, z}, guest->K2_GetActorRotation())) continue;
            cook_calls::invoke_empty(guest, STR("/Script/Engine.Actor:ForceNetUpdate"));
            return true;
        }
#endif
        return false;
    }

    U::UFunction* stock_cook_script(U::UObject* receiver, const U::TCHAR* name, int count, int size)
    {
        auto* function = receiver ? receiver->GetFunctionByNameInChain(U::FName{name, U::FNAME_Find}) : nullptr;
        if (!function || function->GetOuterPrivate() != receiver->GetClassPrivate() ||
            function->GetNumParms() != count || function->GetParmsSize() != size ||
            function->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net)) return nullptr;
        return function;
    }

    U::FProperty* stock_cook_add_input(U::AActor* fire, U::UFunction*& add)
    {
        add = fire->GetFunctionByNameInChain(U::FName{STR("AddFood"), U::FNAME_Find});
        auto* base = find<U::UClass>(stock_cook_base);
        if (!base || !add || add->GetOuterPrivate() != base || add->GetNumParms() != 1 ||
            add->GetReturnProperty() || add->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net)) return nullptr;
        for (auto* property : U::TFieldRange<U::FProperty>(add, U::EFieldIterationFlags::None))
            if (property->HasAnyPropertyFlags(U::CPF_Parm) && !property->HasAnyPropertyFlags(U::CPF_OutParm) &&
                property->GetOffset_Internal() == 0 && property->GetArrayDim() == 1 &&
                property->GetSize() == add->GetParmsSize() &&
                (U::CastField<U::FDoubleProperty>(property) || U::CastField<U::FFloatProperty>(property) ||
                    U::CastField<U::FIntProperty>(property))) return property;
        return nullptr;
    }

    std::string_view stock_cook_interact(U::AActor* pawn, const StockCookTarget& target)
    {
        const auto input = silverfish::stock_door_fixture::press(pawn, target.box, target.center, stock_cook_flag);
        if (input == "door_fixture_stock_focus_missed_exact_knob") return "stock_cook_interaction_focus_missed";
        if (input == "door_fixture_guest_not_at_knob" || input == "door_fixture_guest_input_not_ready" ||
            input == "door_fixture_stock_input_not_ready") return "stock_cook_approach_not_arrived";
        return input;
    }

    std::string stock_cook_eat(const Seat& seat, U::AActor* fire, U::FDoubleProperty* ready,
                              const StockCookStats& stats, std::string_view request)
    {
        const bool empty = request == "empty";
        auto* pawn = static_cast<U::AActor*>(seat.pawn.Get());
        auto* controller = seat.controller.Get();
        const auto target = stock_cook_target(fire);
        if (!target) return "stock_cook_interaction_box_unavailable";
        const auto& center = target->center;
        const auto point = pawn->K2_GetActorLocation();
        if (std::hypot(point.X() - center[0], point.Y() - center[1], point.Z() - center[2]) > 230.)
            return "stock_cook_approach_not_arrived";
        ObjectArray menus(controller, STR("MenuStack"));
        if (menus.size() != 0 || ready->GetPropertyValueInContainer(fire) != 0.)
            return "stock_cook_guest_menu_or_pot_busy";

        auto* world = static_cast<U::UWorld*>(seat.world.Get());
        auto* flame = object_field(fire, STR("FireRef"));
        if (!exact(flame, STR("/Game/Classes/Anomalies/Fire_Camp_BP.Fire_Camp_BP_C")) ||
            !cook_calls::live_actor(flame, world)) return "stock_cook_stock_fire_unavailable";

        auto* close_menu = stock_cook_script(controller, STR("CloseMenu"), 1, 1);
        auto* closed = field<U::FBoolProperty>(close_menu, STR("Success"));
        U::UFunction* add_food{};
        auto* add_input = empty ? nullptr : stock_cook_add_input(fire, add_food);
        if (!closed || closed->GetOffset_Internal() != 0 || !closed->HasAnyPropertyFlags(U::CPF_Parm) ||
            !closed->HasAnyPropertyFlags(U::CPF_OutParm | U::CPF_ReturnParm) || (!empty && !add_input))
            return "stock_cook_widget_schema_unavailable";

        namespace health = silverfish::native_guest_health;
        std::array<std::string, 12> prior_fields;
        const auto prepare_view = [&] {
            std::array<std::string_view, 12> fields;
            std::ranges::transform(prior_fields, fields.begin(), [](const std::string& value) {
                return std::string_view{value};
            });
            return health::prepare(fields, true);
        };
        if (!empty)
        {
            const auto first = request.find('|');
            const auto second = first == request.npos ? request.npos : request.find('|', first + 1);
            if (second == request.npos) return "stock_cook_fixture_health_identity_unavailable";
            const auto session_id = request.substr(0, first);
            const auto visit = request.substr(first + 1, second - first - 1);
            const auto save_scope = request.substr(second + 1);
            auto* hp = field<U::FDoubleProperty>(stats.save, STR("PlayerHealth"));
            auto* maximum = field<U::FDoubleProperty>(pawn, STR("MaxHealth"));
            auto* regen = field<U::FDoubleProperty>(stats.save, STR("PlayerRegen"));
            if (!hp || !maximum || !regen) return "stock_cook_fixture_health_schema_unavailable";
            const auto name = RC::to_utf8_string(pawn->GetFullName());
            const auto current_hp = std::to_string(hp->GetPropertyValueInContainer(stats.save));
            const auto current_max = std::to_string(maximum->GetPropertyValueInContainer(pawn));
            const auto current_food = std::to_string(stats.food->GetPropertyValueInContainer(stats.save));
            const auto current_regen = std::to_string(regen->GetPropertyValueInContainer(stats.save));
            const auto sampled_meal = std::format("vitals:{}:{}",
                silverfish::native_guest_consumable::resident_cooked_meal_sequence(session_id, visit),
                silverfish::native_transport::resident_vitals_use_sequence(session_id, visit));
            prior_fields = {"stock-cook-fixture", "native-guest-health-project",
                std::string{stock_cook_map}, std::string{session_id}, std::string{visit}, std::string{save_scope},
                name, current_hp, current_max, current_food, current_regen, sampled_meal};
            if (!prepare_view()) return "stock_cook_fixture_health_view_not_ready";
        }

        const auto opened = stock_cook_interact(pawn, *target);
        if (opened != "stock_interact_pressed") return std::string(opened);
        auto* menu = menus.size() == 1 ? menus.at(0) : nullptr;
        auto* press = find<U::UFunction>(stock_cook_button);
        if (!exact(menu, stock_cook_widget) || menu->GetWorld() != world ||
            object_field(menu, STR("FireRef")) != fire || !press || press->GetOuterPrivate() != menu->GetClassPrivate() ||
            press->GetNumParms() || press->GetParmsSize() || press->GetReturnProperty() ||
            press->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net))
            return "stock_cook_widget_not_opened_by_interact";
        const auto owner = widget_player(menu);
        if (!owner || (*owner && *owner != controller)) return "stock_cook_widget_owner_unavailable";

        if (add_input)
        {
            alignas(double) std::array<std::byte, sizeof(double)> arguments{};
            if (auto* convert = U::CastField<U::FDoubleProperty>(add_input)) convert->SetPropertyValueInContainer(arguments.data(), 40.);
            else if (auto* convert = U::CastField<U::FFloatProperty>(add_input)) convert->SetPropertyValueInContainer(arguments.data(), 40.f);
            else U::CastField<U::FIntProperty>(add_input)->SetPropertyValueInContainer(arguments.data(), 40);
            fire->ProcessEvent(add_food, arguments.data());
            if (!cook_calls::live_actor(fire, world))
                return "stock_cook_widget_pot_retired";
            // Make one already cooked portion available without waiting out the stock cooking timer.
            ready->SetPropertyValueInContainer(fire, 20.);
        }
        const auto before = stats.read();
        menu->ProcessEvent(press, nullptr);
        if (!live(stats.save) || object_field(pawn, STR("Save")) != stats.save ||
            !cook_calls::live_actor(fire, world))
            return "stock_cook_eat_scope_changed";
        const auto after = stats.read();
        const auto remaining = ready->GetPropertyValueInContainer(fire);
        if (menus.size() == 1 && menus.at(0) == menu)
        {
            std::uint8_t result{};
            controller->ProcessEvent(close_menu, &result);
        }
        if (menus.size() != 0) return "stock_cook_widget_left_open";
        const auto result = std::format("stock-cook-eat\t{}\t{}\t{:.6f}", before, after, remaining);
        if (empty) return result;
        if (prepare_view()) return "stock_cook_older_health_still_eligible";
        const auto current_meal = std::format("vitals:{}:{}",
            silverfish::native_guest_consumable::resident_cooked_meal_sequence(prior_fields[3], prior_fields[4]),
            silverfish::native_transport::resident_vitals_use_sequence(prior_fields[3], prior_fields[4]));
        if (current_meal == prior_fields.back()) return "stock_cook_local_meal_sequence_unchanged";
        prior_fields.back() = current_meal;
        if (!prepare_view()) return "stock_cook_newer_health_view_unavailable";
        return result + "\tolder-health-refused";
    }

    std::string stock_cooked_meal_fixture_run(const Seat& seat, const ZoneFixtureRequest& request, Role role)
    {
        auto* world = static_cast<U::UWorld*>(seat.world.Get());
        auto* pot = stock_cook_pot(world);
        auto* ready = field<U::FDoubleProperty>(pot, STR("Food_AmmountReady"));
        auto* canonical = object_field(seat.instance.Get(), STR("SaveSlot_Ref"));
        StockCookStats local;
        if (!stock_cooked_meal_fixture_enabled() || !ready || !bool_field(seat.pawn.Get(), STR("Dead"), false) ||
            !local.bind(canonical) || object_field(seat.pawn.Get(), STR("Save")) != canonical)
            return "stock_cook_fixture_scope_unavailable";
        const auto remaining = ready->GetPropertyValueInContainer(pot);
        if (!std::isfinite(remaining) || remaining < 0.) return "stock_cook_fixture_portions_unavailable";

        if (role == Role::client)
        {
            if (request.action == 55) return stock_cook_eat(seat, pot, ready, local, request.pawn);
            if (request.action == 56)
            {
                if (request.pawn == "seed" && (remaining != 0. || !local.seed()))
                    return "stock_cook_fixture_local_seed_unverified";
                return std::format("stock-cook-state\t{}\t-\t{:.6f}", local.read(), remaining);
            }
            return "stock_cook_guest_action_unavailable";
        }

        auto* guest = stock_cook_remote(seat, request.pawn);
        auto* detached = object_field(guest, STR("Save"));
        StockCookStats remote;
        if (detached == canonical || !remote.bind(detached)) return "stock_cook_fixture_detached_save_unavailable";
        if (request.action == 56)
            return std::format("stock-cook-state\t{}\t{}\t{:.6f}", local.read(), remote.read(), remaining);
        if (request.action != 54 || remaining != 0.) return "stock_cook_host_action_unavailable";
        const auto target = stock_cook_target(pot);
        if (!target) return "stock_cook_interaction_box_unavailable";
        if (!stock_cook_approach(seat, pot, guest, target->center)) return "stock_cook_fixture_floor_unavailable";
        if (!remote.seed()) return "stock_cook_fixture_seed_unverified";
        return "stock-cook-staged";
    }
}

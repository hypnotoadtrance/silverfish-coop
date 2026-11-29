#include "save_scope.hpp"
#include "guest_join.hpp"
#include "inventory_census.hpp"
#include "session_observation.hpp"
#include "stock_board_contract.hpp"
#include "title_entry.hpp"
#include "title_startup.hpp"
#include "world_path.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

#include <LuaMadeSimple/LuaMadeSimple.hpp>
#include <LuaType/LuaAActor.hpp>
#include <LuaType/LuaUObject.hpp>
#include <LuaType/LuaUWorld.hpp>
#include <Unreal/AActor.hpp>
#include <Unreal/Core/Containers/FString.hpp>
#include <Unreal/CoreUObject/UObject/Class.hpp>
#include <Unreal/CoreUObject/UObject/FStrProperty.hpp>
#include <Unreal/FFrame.hpp>
#include <Unreal/FWeakObjectPtr.hpp>
#include <Unreal/UObjectHashTables.hpp>
#include <Unreal/UnrealInitializer.hpp>
#include <Unreal/World.hpp>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

namespace
{
    namespace U = RC::Unreal;
    namespace title = silverfish::native_title_entry;
    namespace scope = silverfish::native_save_scope;
    namespace fresh = silverfish::native_fresh_clock;
    namespace guest_join = silverfish::native_guest_join;
    using Lua = RC::LuaMadeSimple::Lua;
    constexpr auto title_required = "Switch co-op save scope at the stock title";
    constexpr auto scope_mismatch = "The co-op save scope did not match";
    constexpr auto statics_path = STR("/Script/Engine.Default__GameplayStatics");
    constexpr auto save_slot_path = STR("/Script/Engine.GameplayStatics:SaveGameToSlot");
    constexpr auto load_slot_path = STR("/Script/Engine.GameplayStatics:LoadGameFromSlot");
    constexpr auto exists_slot_path = STR("/Script/Engine.GameplayStatics:DoesSaveGameExist");
    constexpr auto slot_name = STR("SlotName");

    struct Route
    {
        std::string id;
        std::wstring prefix, directory, raw_root, absolute_root;
    };

    // The stock async actions take their slot at construction. The hook holds
    // the same immutable route for the duration of one argument rewrite.
    std::mutex lifecycle;
    std::shared_ptr<const Route> selected;
    std::uint64_t generation{};

    thread_local std::wstring_view explicit_generation_slot;

    struct ExplicitGenerationSlot
    {
        std::wstring_view previous;

        explicit ExplicitGenerationSlot(std::wstring_view slot) : previous(explicit_generation_slot) { explicit_generation_slot = slot; }
        ~ExplicitGenerationSlot() { explicit_generation_slot = previous; }
    };

    struct GuestStartLease
    {
        std::string session, visit, map;
        std::int32_t seed;
        std::int64_t milliseconds;
        fresh::StaticSeed static_seed;

        explicit GuestStartLease(const scope::GuestStart& start)
            : session(start.session), visit(start.visit), map(start.map), seed(start.seed),
              milliseconds(start.milliseconds), static_seed(start.static_seed) {}

        bool matches(const scope::GuestStart& start) const
        {
            return session == start.session && visit == start.visit && map == start.map && seed == start.seed &&
                milliseconds == start.milliseconds && static_seed == start.static_seed;
        }
    };

    struct GuestView
    {
        U::FWeakObjectPtr instance, save, previous_save;
        std::wstring slot, previous_slot;
        bool previous_autosave{};
        std::optional<double> previous_travel_step;
        std::optional<GuestStartLease> start;
    };

    std::optional<GuestView> guest;
    bool creating_guest{}, guest_restored{};

    struct GuestReference
    {
        U::FWeakObjectPtr instance, save;
    };

    std::optional<GuestReference> retired_guest;

    enum class HostResumeOwner { private_proof, ordinary_host };

    struct HostResume
    {
        std::shared_ptr<const Route> route;
        U::FWeakObjectPtr instance, save, previous_save;
        std::wstring slot;
        double previous_travel_step;
        bool previous_autosave;
        HostResumeOwner owner;
        std::optional<double> previous_carry, installed_carry;
        bool owns_previous_reference{}, owns_save_reference{};

        bool owns(const std::shared_ptr<const Route>& selected_route, U::UObject* expected_instance,
                  const U::UObject* expected_save) const
        {
            return route == selected_route && instance.Get() == expected_instance && save.Get() == expected_save;
        }
    };

    std::optional<HostResume> host_resume;
    std::atomic<bool> retired_host_resume{};

    struct CreatorSave
    {
        std::shared_ptr<const Route> route;
        U::FWeakObjectPtr instance, source, save, previous_save;
        std::wstring slot, previous_slot;
        bool previous_autosave{}, owns_previous_reference{}, owns_save_reference{};
        scope::CreatorMode mode;
        bool host_adopted{};

        bool owns(const std::shared_ptr<const Route>& expected_route, U::UObject* expected_instance,
            const U::UObject* expected_save) const
        {
            return route == expected_route && instance.Get() == expected_instance && save.Get() == expected_save;
        }
    };

    std::optional<CreatorSave> creator_save;

    struct Target
    {
        const U::TCHAR* path;
        int parameter;
        bool directory{};
    };

    constexpr std::array targets{
        Target{save_slot_path, 1},
        Target{load_slot_path, 0},
        Target{exists_slot_path, 0},
        Target{STR("/Script/Engine.GameplayStatics:DeleteGameInSlot"), 0},
        Target{STR("/Script/Engine.AsyncActionHandleSaveGame:AsyncLoadGameFromSlot"), 1},
        Target{STR("/Script/Engine.AsyncActionHandleSaveGame:AsyncSaveGameToSlot"), 2},
        Target{STR("/Script/BlueprintFileUtils.BlueprintFileUtilsBPLibrary:FindFiles"), 0, true},
    };

    struct Hook
    {
        U::FWeakObjectPtr function;
        U::CallbackId callback{U::InvalidCallbackId};
    };

    std::array<Hook, targets.size()> hooks;
    bool installed{};

    std::shared_ptr<const Route> current_route()
    {
        std::scoped_lock lock{lifecycle};
        return selected;
    }

    bool hex_token(std::string_view token)
    {
        return token.size() == 32 && std::ranges::all_of(token, [](char letter) {
            return (letter >= '0' && letter <= '9') || (letter >= 'a' && letter <= 'f');
        });
    }

    bool scope_id(std::string_view id) { return hex_token(id) && id.find_first_not_of('0') != id.npos; }

    bool live(U::UObject* object)
    {
        constexpr auto excluded = static_cast<U::EObjectFlags>(U::RF_ClassDefaultObject | U::RF_ArchetypeObject |
            U::RF_BeginDestroyed | U::RF_FinishDestroyed);
        return object && !object->HasAnyFlags(excluded) && !object->IsUnreachable();
    }

    template <typename Type>
    Type* loaded(U::FWeakObjectPtr& cache, const U::TCHAR* path)
    {
        if (auto* value = cache.Get()) return static_cast<Type*>(value);
        auto* value = U::Cast<Type>(U::FUObjectHashTables::StaticFindObjectByPath(nullptr, path, false, true));
        cache = value;
        return value;
    }

    U::UClass* loaded_class(U::FWeakObjectPtr& cache, const U::TCHAR* path) { return loaded<U::UClass>(cache, path); }

    template <typename Property>
    Property* field(U::UObject* owner, const U::TCHAR* name)
    {
        auto* property = owner ? U::CastField<Property>(owner->GetPropertyByNameInChain(name)) : nullptr;
        return property && property->GetArrayDim() == 1 ? property : nullptr;
    }

    U::UObject* object(U::UObject* owner, const U::TCHAR* name)
    {
        auto* property = field<U::FObjectProperty>(owner, name);
        return property ? property->GetObjectPropertyValue(property->ContainerPtrToValuePtr<void>(owner)) : nullptr;
    }

    std::wstring_view view(const U::FString& text)
    {
        return {*text, static_cast<std::size_t>(text.Len())};
    }

    struct GuestFields
    {
        U::UObject* instance{};
        U::UClass* save_class{};
        U::FObjectProperty* save{};
        U::FStrProperty* slot{};
        U::FBoolProperty* autosave{};
        U::FDoubleProperty* travel_step{};
        bool at_title{};

        U::UObject* current_save() const
        {
            return save->GetObjectPropertyValue(save->ContainerPtrToValuePtr<void>(instance));
        }

        void set_save(U::UObject* object) const
        {
            save->SetObjectPropertyValue(save->ContainerPtrToValuePtr<void>(instance), object);
        }

        std::wstring_view current_slot() const { return view(slot->GetPropertyValueInContainer(instance)); }
        bool current_autosave() const { return autosave->GetPropertyValueInContainer(instance); }
        bool installed(U::UObject* new_save, std::wstring_view new_slot) const
        {
            return current_save() == new_save && current_slot() == new_slot && !current_autosave();
        }

        void install(U::UObject* new_save, const std::wstring& new_slot) const
        {
            if (current_slot() != new_slot) slot->SetPropertyValueInContainer(instance, U::FString{new_slot});
            if (current_save() != new_save) set_save(new_save);
            if (current_autosave()) autosave->SetPropertyValueInContainer(instance, false);
        }
    };

    struct SaveWorld
    {
        U::UObject* instance{};
        bool at_title{};
        U::UObject* local_player{};
        U::UObject* driver{};
        U::UObject* server{};
    };

    std::optional<SaveWorld> save_world(U::UWorld* world, std::string_view* reason = nullptr, bool listen_host = false,
        bool allow_stock_editor = false)
    {
        const auto refuse = [reason](std::string_view error) -> std::optional<SaveWorld> {
            if (reason) *reason = error;
            return {};
        };
        if (!U::UnrealInitializer::ShouldUseHashTables() || !live(world)) return refuse("guest_save_world_unavailable");
        static U::FWeakObjectPtr world_type, instance_type, local_type, viewport_type;
        if (world->GetClassPrivate() != loaded_class(world_type, STR("/Script/Engine.World"))) return refuse("guest_save_world_class");
        auto* instance = object(world, STR("OwningGameInstance"));
        if (!live(instance) || instance->GetClassPrivate() != loaded_class(instance_type,
            STR("/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C"))) return refuse("guest_save_game_instance");

        auto* local_players = field<U::FArrayProperty>(instance, STR("LocalPlayers"));
        auto* entry = local_players ? U::CastField<U::FObjectProperty>(local_players->GetInner()) : nullptr;
        if (!entry || entry->GetArrayDim() != 1) return refuse("guest_save_local_player_schema");
        U::FScriptArrayHelper players(local_players, local_players->ContainerPtrToValuePtr<void>(instance));
        if (players.Num() != 1) return refuse("guest_save_local_player_count");
        auto* local = entry->GetObjectPropertyValue(players.GetRawPtr(0));
        auto* local_class = loaded_class(local_type, STR("/Script/Engine.LocalPlayer"));
        auto* viewport = live(local) && local_class && local->IsA(local_class) ? object(local, STR("ViewportClient")) : nullptr;
        if (!live(viewport) || viewport->GetClassPrivate() != loaded_class(viewport_type, STR("/Script/Engine.GameViewportClient")) ||
            viewport->GetOuterPrivate() != instance->GetOuterPrivate() || object(viewport, STR("World")) != world ||
            object(viewport, STR("GameInstance")) != instance) return refuse("guest_save_current_viewport");

        auto* driver_field = field<U::FObjectProperty>(world, STR("NetDriver"));
        if (!driver_field) return refuse("guest_save_net_driver_schema");
        auto* driver = driver_field->GetObjectPropertyValue(driver_field->ContainerPtrToValuePtr<void>(world));
        const bool at_title = world->GetPathName() == STR("/Game/Classes/Maps/MainMenu_P.MainMenu_P");
        if (at_title) return driver == nullptr ? std::optional{SaveWorld{instance, true, local}}
            : refuse("guest_save_net_driver_scope");
        if (allow_stock_editor && world->GetPathName() ==
            STR("/Game/Classes/Maps/CharacterSelect_Map_P.CharacterSelect_Map_P"))
            return !driver ? std::optional{SaveWorld{instance, false, local}} : refuse("creator_save_editor_driver");
        if (!live(driver) || object(driver, STR("World")) != world) return refuse("guest_save_net_driver_scope");
        auto* connection = field<U::FObjectProperty>(driver, STR("ServerConnection"));
        if (!connection) return refuse("guest_save_net_driver_scope");
        auto* server = connection->GetObjectPropertyValue(connection->ContainerPtrToValuePtr<void>(driver));
        if (listen_host ? server != nullptr : !live(server)) return refuse("guest_save_net_driver_scope");
        return SaveWorld{instance, false, local, driver, server};
    }

    std::optional<GuestFields> save_fields(const SaveWorld& current, std::string_view* reason)
    {
        auto* instance = current.instance;

        static U::FWeakObjectPtr save_type;
        auto* save_class = loaded_class(save_type, STR("/Game/Classes/Global/SaveGame_BP.SaveGame_BP_C"));
        auto* save = field<U::FObjectProperty>(instance, STR("SaveSlot_Ref"));
        auto* slot = field<U::FStrProperty>(instance, STR("CurrentSaveSlot"));
        auto* autosave = field<U::FBoolProperty>(instance, STR("SaveAfterTransition"));
        auto* step = field<U::FDoubleProperty>(instance, STR("Travel_TimeStep"));
        if (!save_class || !save || save->GetPropertyClass().Get() != save_class || !slot || !autosave)
        {
            if (reason) *reason = "guest_save_view_schema";
            return {};
        }
        return GuestFields{instance, save_class, save, slot, autosave, step, current.at_title};
    }

    std::optional<GuestFields> guest_fields(U::UWorld* world, std::string_view* reason = nullptr, bool listen_host = false)
    {
        const auto current = save_world(world, reason, listen_host);
        return current ? save_fields(*current, reason) : std::nullopt;
    }

    bool valid_eather_carry(double value) { return std::isfinite(value) && value >= 0 && value < 1; }

    struct EatherField
    {
        U::FDoubleProperty* wide{};
        U::FFloatProperty* narrow{};

        std::optional<double> read(U::UObject* instance) const
        {
            std::optional<double> value;
            if (wide) value = wide->GetPropertyValueInContainer(instance);
            else if (narrow) value = narrow->GetPropertyValueInContainer(instance);
            return value && valid_eather_carry(*value) ? value : std::nullopt;
        }

        void write(U::UObject* instance, double value) const
        {
            if (wide) wide->SetPropertyValueInContainer(instance, value);
            else if (narrow) narrow->SetPropertyValueInContainer(instance, static_cast<float>(value));
        }
    };

    EatherField stock_eather_field(U::UObject* instance)
    {
        if (auto* carry = field<U::FDoubleProperty>(instance, STR("EatherRemainder")))
            return {carry};
        return {nullptr, field<U::FFloatProperty>(instance, STR("EatherRemainder"))};
    }

    struct LocalPawn
    {
        GuestFields fields;
        U::UObject* controller;
        U::AActor* pawn;
        U::FObjectProperty* pawn_save;

        U::UObject* current_save() const
        {
            return pawn_save->GetObjectPropertyValue(pawn_save->ContainerPtrToValuePtr<void>(pawn));
        }

        void set_save(U::UObject* save) const
        {
            pawn_save->SetObjectPropertyValue(pawn_save->ContainerPtrToValuePtr<void>(pawn), save);
        }
    };

    bool local_stock_actor(U::UObject* actor, U::UClass* type, U::UWorld* world, int expected_role)
    {
        if (!type || !live(actor) || actor->GetClassPrivate() != type) return false;
        auto* role = field<U::FByteProperty>(actor, STR("Role"));
        auto* destroying = field<U::FBoolProperty>(actor, STR("bActorIsBeingDestroyed"));
        return role && role->GetPropertyValueInContainer(actor) == expected_role && destroying &&
            !destroying->GetPropertyValueInContainer(actor) && static_cast<U::AActor*>(actor)->GetWorld() == world;
    }

    std::optional<GuestFields> host_restore_fields(U::UWorld* world, U::UObject* controller)
    {
        const auto current = save_world(world);
        if (!current || !current->at_title) return {};
        static U::FWeakObjectPtr controller_type;
        auto* type = loaded_class(controller_type, STR("/Game/Classes/Player/PlayerControler_FP.PlayerControler_FP_C"));
        if (!local_stock_actor(controller, type, world, 3) || object(controller, STR("Player")) != current->local_player ||
            object(current->local_player, STR("PlayerController")) != controller) return {};
        return save_fields(*current, nullptr);
    }

    std::optional<LocalPawn> current_local_pawn(U::UWorld* world, bool listen_host)
    {
        const auto current = save_world(world, nullptr, listen_host);
        if (!current || current->at_title || (!listen_host && object(current->server, STR("Driver")) != current->driver)) return {};
        const auto fields = save_fields(*current, nullptr);
        if (!fields) return {};
        const int role = listen_host ? 3 : 2;
        static U::FWeakObjectPtr controller_type, pawn_type;
        auto* controller = object(current->local_player, STR("PlayerController"));
        auto* controller_class = loaded_class(controller_type, STR("/Game/Classes/Player/PlayerControler_FP.PlayerControler_FP_C"));
        if (!local_stock_actor(controller, controller_class, world, role) || object(controller, STR("Player")) != current->local_player)
            return {};
        auto* pawn = object(controller, STR("Pawn"));
        auto* pawn_class = loaded_class(pawn_type, STR("/Game/Classes/Player/Player_FP.Player_FP_C"));
        if (!local_stock_actor(pawn, pawn_class, world, role) || object(pawn, STR("Controller")) != controller) return {};
        auto* pawn_save = field<U::FObjectProperty>(pawn, STR("Save"));
        if (!pawn_save || pawn_save->GetPropertyClass().Get() != fields->save_class) return {};
        return LocalPawn{*fields, controller, static_cast<U::AActor*>(pawn), pawn_save};
    }

    bool world_matches_map(U::UWorld* world, std::string_view map)
    {
        const auto name = world->GetPathName();
        const std::wstring_view path{name};
        return silverfish::world_path::object(path) && std::ranges::equal(path.substr(0, path.find('.')), map);
    }

    U::UObject* create_guest_save(U::UClass* save_class, std::string_view& reason)
    {
        const auto refuse = [&reason](std::string_view error) -> U::UObject* { reason = error; return nullptr; };
        static U::FWeakObjectPtr receiver_cache, function_cache, save_type;
        auto* receiver = loaded<U::UObject>(receiver_cache, statics_path);
        auto* function = loaded<U::UFunction>(function_cache, STR("/Script/Engine.GameplayStatics:CreateSaveGameObject"));
        auto* base = loaded_class(save_type, STR("/Script/Engine.SaveGame"));
        auto* input = field<U::FClassProperty>(function, STR("SaveGameClass"));
        auto* output = field<U::FObjectProperty>(function, STR("ReturnValue"));
        struct Arguments { U::UClass* type; U::UObject* result{}; } args{save_class};
        if (!receiver || !receiver->HasAnyFlags(U::RF_ClassDefaultObject) || !function ||
            function->GetOuterPrivate() != receiver->GetClassPrivate()) return refuse("guest_save_factory_owner");
        if (!base || !save_class->IsChildOf(base)) return refuse("guest_save_factory_base_class");
        if (!function->HasAllFunctionFlags(U::FUNC_Native | U::FUNC_Static) || function->GetNumParms() != 2 ||
            function->GetParmsSize() != sizeof(Arguments)) return refuse("guest_save_factory_signature");
        if (!input || !input->HasAnyPropertyFlags(U::CPF_Parm) || input->GetSize() != sizeof(args.type) ||
            input->GetOffset_Internal() != offsetof(Arguments, type)) return refuse("guest_save_factory_input");
        if (input->GetMetaClass().Get() != base) return refuse("guest_save_factory_input_class");
        if (!output || output != function->GetReturnProperty() || output->GetSize() != sizeof(args.result) ||
            output->GetOffset_Internal() != offsetof(Arguments, result)) return refuse("guest_save_factory_output");
        if (output->GetPropertyClass().Get() != base) return refuse("guest_save_factory_output_class");
        receiver->ProcessEvent(function, &args);
        if (!live(args.result) || args.result->GetClassPrivate() != save_class) return refuse("guest_save_factory_result");
        auto* outer = args.result->GetOuterPrivate();
        if (!live(outer) || outer->GetPathName() != STR("/Engine/Transient")) return refuse("guest_save_factory_result_outer");
        return args.result;
    }

    U::FArrayProperty* save_references(U::UObject* instance)
    {
        auto* references = field<U::FArrayProperty>(instance, STR("ReferencedObjects"));
        auto* entry = references ? U::CastField<U::FObjectProperty>(references->GetInner()) : nullptr;
        return entry && entry->GetArrayDim() == 1 ? references : nullptr;
    }

    // GameInstance's reflected references retain a scoped save through stock
    // slot swaps. Work with a pre-existing reference only when its ownership
    // can be recorded separately from a reference added by this call.
    bool reference_save(U::UObject* instance, U::UObject* save, bool retain, bool* added = nullptr)
    {
        if (!live(instance) || !live(save)) return !retain;
        auto* references = save_references(instance);
        if (!references) return false;
        auto* entry = U::CastField<U::FObjectProperty>(references->GetInner());
        U::FScriptArrayHelper objects(references, references->ContainerPtrToValuePtr<void>(instance));
        for (int index = 0; index < objects.Num(); ++index)
        {
            if (entry->GetObjectPropertyValue(objects.GetRawPtr(index)) != save) continue;
            if (retain) return added != nullptr;
            objects.RemoveValues(index, 1);
            return true;
        }
        if (!retain) return true;
        const auto index = objects.AddValue();
        if (index < 0 || index >= objects.Num()) return false;
        auto* storage = objects.GetRawPtr(index);
        entry->SetObjectPropertyValue(storage, save);
        if (entry->GetObjectPropertyValue(storage) == save)
        {
            if (added) *added = true;
            return true;
        }
        objects.RemoveValues(index, 1);
        return false;
    }

    bool release_retired_guest()
    {
        if (!retired_guest) return true;
        if (!U::IsInGameThreadRaw() || !reference_save(retired_guest->instance.Get(), retired_guest->save.Get(), false))
            return false;
        retired_guest.reset();
        return true;
    }

    bool restore_creator_view_locked(U::UObject* instance, bool& mutated)
    {
        if (!creator_save) return true;
        if (!U::IsInGameThreadRaw()) return false;
        auto& creator = *creator_save;
        auto* owner = creator.instance.Get();
        if (instance && instance != owner) return false;
        if (live(owner))
        {
            const auto fields = save_fields({owner, false}, nullptr);
            if (!fields) return false;
            auto* previous = creator.previous_save.Get();
            auto* current = fields->current_save();
            auto* save = creator.save.Get();
            // Repair only the view and working slot that this creator installed.
            const bool restore_save = save && current == save;
            const bool restore_slot = fields->current_slot() == creator.slot;
            if (restore_save) fields->set_save(previous);
            if (restore_slot) fields->slot->SetPropertyValueInContainer(owner, U::FString{creator.previous_slot});
            if (restore_save || restore_slot)
                fields->autosave->SetPropertyValueInContainer(owner, creator.previous_autosave);
            if ((restore_save && fields->current_save() != previous) ||
                (restore_slot && fields->current_slot() != creator.previous_slot) ||
                ((restore_save || restore_slot) && fields->current_autosave() != creator.previous_autosave)) return false;
            if (creator.owns_save_reference && !reference_save(owner, save, false)) return false;
            creator.owns_save_reference = false;
            if (creator.owns_previous_reference && !reference_save(owner, previous, false)) return false;
        }
        creator_save.reset();
        mutated = true;
        return true;
    }

    void retire_guest()
    {
        if (guest)
        {
            retired_guest = GuestReference{guest->instance, guest->save};
            guest.reset();
        }
        release_retired_guest();
    }

    bool restore_host_locked(U::UObject* required_instance, bool& mutated)
    {
        if (!host_resume) return true;
        if (!U::IsInGameThreadRaw()) return false;
        auto& resume = *host_resume;
        auto* instance = resume.instance.Get();
        if (required_instance && instance != required_instance) return false;
        if (live(instance))
        {
            const auto fields = save_fields({instance, true}, nullptr);
            if (!fields) return false;
            auto* save = resume.save.Get();
            const bool restore_save = save && fields->current_save() == save;
            auto* previous = resume.previous_save.Get();
            if (restore_save && (!live(previous) || previous->GetClassPrivate() != fields->save_class)) return false;
            const auto carry = resume.previous_carry ? stock_eather_field(instance) : EatherField{};
            if (resume.previous_carry && !carry.wide && !carry.narrow) return false;
            const auto current_carry = carry.read(instance);
            const bool restore_carry = resume.previous_carry && current_carry != resume.previous_carry &&
                (restore_save || current_carry == resume.installed_carry);
            if (restore_carry)
            {
                carry.write(instance, *resume.previous_carry);
                mutated = true;
                if (carry.read(instance) != resume.previous_carry) return false;
            }
            // The stock title may already have replaced the SaveSlot_Ref.
            // Repair our binding only if it is still the one we installed.
            if (restore_save) fields->set_save(previous);
            const bool restore_autosave = !fields->current_autosave() && resume.previous_autosave;
            if (restore_autosave) fields->autosave->SetPropertyValueInContainer(instance, true);
            const bool restore_step = fields->travel_step && resume.previous_travel_step != 0.0 &&
                fields->travel_step->GetPropertyValueInContainer(instance) == 0.0;
            if (restore_step) fields->travel_step->SetPropertyValueInContainer(instance, resume.previous_travel_step);
            mutated = mutated || restore_save || restore_autosave || restore_step;
            if ((restore_save && fields->current_save() != previous) || (restore_autosave && !fields->current_autosave()) ||
                (restore_step && fields->travel_step->GetPropertyValueInContainer(instance) != resume.previous_travel_step))
                return false;
            if (resume.owns_save_reference && !reference_save(instance, save, false)) return false;
            resume.owns_save_reference = false;
            if (resume.owns_previous_reference && !reference_save(instance, previous, false)) return false;
        }
        host_resume.reset();
        retired_host_resume.store(false, std::memory_order_release);
        mutated = true;
        return true;
    }

    void retire_host_resume()
    {
        bool mutated{};
        if (!restore_host_locked(nullptr, mutated)) retired_host_resume.store(true, std::memory_order_release);
    }

    U::UObject* install_guest(const GuestFields& fields)
    {
        auto* save = guest->save.Get();
        if (guest->instance.Get() != fields.instance || !live(save) || save->GetClassPrivate() != fields.save_class) return nullptr;
        fields.install(save, guest->slot);
        return fields.installed(save, guest->slot) ? save : nullptr;
    }

    scope::GuestGenerationResult bind_guest_locked(const LocalPawn& binding)
    {
        auto* save = guest->save.Get();
        if (!live(save) || save->GetClassPrivate() != binding.fields.save_class)
            return {nullptr, "guest_arrival_save"};
        const bool install = !binding.fields.installed(save, guest->slot);
        if (install && !install_guest(binding.fields))
            return {nullptr, "guest_arrival_instance_readback", true};
        const bool rebind = binding.current_save() != save;
        if (rebind)
        {
            binding.set_save(save);
            if (binding.current_save() != save) return {nullptr, "guest_arrival_pawn_readback", true};
        }
        return {save, {}, install || rebind};
    }

    bool owns_guest_view(const GuestFields& fields, std::string_view id, const U::UObject* expected_save)
    {
        return expected_save && selected && selected->id == id && guest &&
            guest->instance.Get() == fields.instance && guest->save.Get() == expected_save;
    }

    U::UObject* prepare_guest(U::UWorld* world, std::string_view id, std::string_view& reason, bool& created)
    {
        const auto refuse = [&reason](std::string_view error) -> U::UObject* { reason = error; return nullptr; };
        const auto fields = guest_fields(world, &reason);
        if (!fields) return nullptr;
        std::shared_ptr<const Route> lease;
        {
            std::scoped_lock lock{lifecycle};
            if (!selected || selected->id != id || creating_guest || guest_restored || host_resume || creator_save)
                return refuse("guest_save_route_unavailable");
            if (guest)
            {
                auto* save = install_guest(*fields);
                return save ? save : refuse("guest_save_reinstall");
            }
            if (!fields->at_title) return refuse("guest_save_prepare_title_required");
            if (!save_references(fields->instance)) return refuse("guest_save_reference_schema");
            lease = selected;
            creating_guest = true;
        }
        struct FinishCreation
        {
            ~FinishCreation()
            {
                std::scoped_lock lock{lifecycle};
                creating_guest = false;
            }
        } finish_creation;

        // Release the lifecycle lock while the engine executes the reflected
        // constructor. Recheck the route and live objects before installing.
        U::FWeakObjectPtr owning_world{world}, owning_instance{fields->instance};
        auto* save = create_guest_save(fields->save_class, reason);
        if (!save) return nullptr;
        const auto current = guest_fields(U::Cast<U::UWorld>(owning_world.Get()), &reason);
        if (!current) return nullptr;
        if (!current->at_title || current->instance != owning_instance.Get() || current->save_class != fields->save_class)
            return refuse("guest_save_factory_changed_world");

        std::scoped_lock lock{lifecycle};
        if (selected != lease || guest || !live(save) || current->current_save() == save)
            return refuse("guest_save_factory_changed_scope");
        auto* previous = current->current_save();
        GuestView snapshot{current->instance, save, live(previous) ? previous : nullptr,
            L"SFCoopGuest_" + RC::to_wstring(id), std::wstring{current->current_slot()}, current->current_autosave()};
        if (!reference_save(current->instance, save, true)) return refuse("guest_save_reference_readback");
        guest.emplace(std::move(snapshot));
        if (!install_guest(*current)) return refuse("guest_save_install_readback");
        created = true;
        return save;
    }

    fresh::GuestWorldResult project_guest_start(U::UWorld* world, U::UObject* controller,
        U::UObject* save, const std::shared_ptr<const Route>& lease, const scope::GuestStart& start)
    {
        const auto projected = fresh::prepare_guest_world(world, controller, save, lease->id,
            start.seed, start.milliseconds, start.static_seed);
        const auto fields = guest_fields(world);
        std::scoped_lock lock{lifecycle};
        if (selected != lease || !guest || guest->save.Get() != save)
            return {"guest_world_start_scope_changed", {}};
        // Keep the step from before the first departure when the same guest
        // save is staged again for reconnect or travel.
        if (projected.previous_step && !guest->previous_travel_step) guest->previous_travel_step = projected.previous_step;
        if (projected.status != "applied") return projected;
        if (!fields || !fields->at_title || fields->instance != guest->instance.Get() ||
            !fields->installed(save, guest->slot) || !fields->travel_step ||
            fields->travel_step->GetPropertyValueInContainer(fields->instance) != 0 || !projected.previous_step)
            return {"guest_world_start_readback", {}};
        guest->start.emplace(start);
        return projected;
    }

    scope::GuestGenerationResult prepare_guest_for_visit(U::UWorld* world, U::UObject* controller,
        std::string_view id, const scope::GuestStart* start, bool ordinary)
    {
        if (!U::IsInGameThreadRaw() || !scope_id(id) || (start && (!scope_id(start->session) ||
            !scope_id(start->visit) || !silverfish::world_path::package(start->map) ||
            start->map == "/Game/Classes/Maps/MainMenu_P" || start->milliseconds <= 0 ||
            start->milliseconds > fresh::max_guest_milliseconds)))
            return {nullptr, "guest_world_start_values"};
        const auto report = title::observe({world, controller, title::Phase::ready});
        if (!report || !report->ready()) return {nullptr, "guest_world_start_title"};

        std::shared_ptr<const Route> lease;
        bool installed{};
        {
            std::scoped_lock lock{lifecycle};
            if (!selected || selected->id != id || (guest && start &&
                (guest->start ? guest->start->session != start->session : !ordinary)))
                return {nullptr, "guest_world_start_scope"};
            lease = selected;
            if (!start && guest)
            {
                const auto fields = guest_fields(world);
                auto* existing = guest->save.Get();
                installed = fields && owns_guest_view(*fields, id, existing) && fields->installed(existing, guest->slot);
            }
        }

        std::string_view reason;
        bool created{};
        auto* save = prepare_guest(world, id, reason, created);
        if (!save)
        {
            std::scoped_lock lock{lifecycle};
            return {nullptr, reason, selected == lease && guest.has_value()};
        }
        if (!start) return {save, {}, created || !installed};
        const auto projected = project_guest_start(world, controller, save, lease, *start);
        if (projected.status != "applied") return {nullptr, projected.status, true};
        return {save, {}, true};
    }

    bool restore_guest_locked(const GuestFields& fields, std::string_view id, std::string_view& reason, bool& mutated)
    {
        const auto refuse = [&reason](std::string_view error) { reason = error; return false; };
        if (!fields.at_title) return refuse("guest_save_restore_title_required");
        if (!selected || selected->id != id) return refuse("guest_save_route_unavailable");
        if (!guest) return true;
        if (guest->instance.Get() != fields.instance) return refuse("guest_save_restore_instance");
        if (guest->previous_travel_step && !fields.travel_step) return refuse("guest_save_travel_schema");

        auto* save = guest->save.Get();
        auto* previous = guest->previous_save.Get();
        if (!live(previous) || !previous->IsA(fields.save_class)) previous = nullptr;
        const bool restore_slot = fields.current_slot() == guest->slot;
        const bool restore_save = save && fields.current_save() == save;
        const bool restore_travel = guest->previous_travel_step &&
            fields.travel_step->GetPropertyValueInContainer(fields.instance) == 0;
        mutated = restore_slot || restore_save || restore_travel || fields.current_autosave() != guest->previous_autosave;
        if (restore_slot) fields.slot->SetPropertyValueInContainer(fields.instance, U::FString{guest->previous_slot});
        if (restore_save) fields.set_save(previous);
        fields.autosave->SetPropertyValueInContainer(fields.instance, guest->previous_autosave);
        if (restore_travel) fields.travel_step->SetPropertyValueInContainer(fields.instance, *guest->previous_travel_step);

        if ((restore_slot && fields.current_slot() != guest->previous_slot) ||
            (restore_save && fields.current_save() != previous) || fields.current_autosave() != guest->previous_autosave ||
            (restore_travel && fields.travel_step->GetPropertyValueInContainer(fields.instance) != *guest->previous_travel_step))
            return refuse("guest_save_restore_readback");
        if (!reference_save(fields.instance, save, false)) return refuse("guest_save_reference_release");
        guest.reset();
        guest_restored = true;
        mutated = true;
        return true;
    }

    wchar_t lower_ascii(wchar_t letter)
    {
        return letter >= L'A' && letter <= L'Z' ? letter + (L'a' - L'A') : letter;
    }

    std::wstring normalize(std::wstring_view path)
    {
        std::wstring result;
        result.reserve(path.size());
        for (auto letter : path)
        {
            if (letter == L'\\') letter = L'/';
            if (letter == L'/' && !result.empty() && result.back() == L'/') continue;
            result.push_back(lower_ascii(letter));
        }
        if (!result.empty() && result.back() == L'/') result.pop_back();
        return result;
    }

    std::wstring attribute_path(std::wstring path)
    {
        // Save routing qualifies an absolute drive path through Unreal.
        // Win32's extended syntax needs backslashes and also covers long profiles.
        std::ranges::replace(path, L'/', L'\\');
        return L"\\\\?\\" + path;
    }

    bool invalid_slot(std::wstring_view value)
    {
        return value.empty() || value == L"." || value == L".." ||
            value.find_first_of(L"/\\:<>|?*\"") != value.npos ||
            std::ranges::any_of(value, [](wchar_t letter) { return letter < 32 || letter == 127; });
    }

    U::FStrProperty* input(U::UFunction* function, int index)
    {
        for (auto* candidate : U::TFieldRange<U::FProperty>(function, U::EFieldIterationFlags::IncludeDeprecated))
        {
            if (!candidate->HasAnyPropertyFlags(U::CPF_Parm) || candidate->HasAnyPropertyFlags(U::CPF_ReturnParm)) continue;
            if (index-- != 0) continue;

            const auto offset = candidate->GetOffset_Internal();
            if (candidate->GetArrayDim() != 1 || candidate->GetSize() != sizeof(U::FString) ||
                offset < 0 || offset % alignof(U::FString) != 0 || offset + sizeof(U::FString) > function->GetParmsSize()) return nullptr;
            return U::CastField<U::FStrProperty>(candidate);
        }
        return nullptr;
    }

    bool generation_slot(std::string_view slot)
    {
        constexpr std::string_view prefix = "SFCoop_";
        return slot.starts_with(prefix) && hex_token(slot.substr(prefix.size()));
    }

    bool stock_function(U::UObject* receiver, U::UFunction* function, int parameters,
        std::size_t minimum, std::size_t maximum)
    {
        return receiver && receiver->HasAnyFlags(U::RF_ClassDefaultObject) && function &&
            function->GetOuterPrivate() == receiver->GetClassPrivate() && function->GetFunc() &&
            function->HasAllFunctionFlags(U::FUNC_Native | U::FUNC_Static) && function->GetNumParms() == parameters &&
            function->GetParmsSize() >= minimum && function->GetParmsSize() <= maximum;
    }

    bool slot_arguments(U::UFunction* function, int slot_parameter, int slot_offset, int user_offset)
    {
        auto* slot = input(function, slot_parameter);
        auto* user = field<U::FIntProperty>(function, STR("UserIndex"));
        return slot && slot->GetFName() == U::FName{slot_name, U::FNAME_Find} &&
            slot->GetOffset_Internal() == slot_offset && user && user->HasAnyPropertyFlags(U::CPF_Parm) &&
            !user->HasAnyPropertyFlags(U::CPF_OutParm | U::CPF_ReturnParm) && user->GetSize() == sizeof(std::int32_t) &&
            user->GetOffset_Internal() == user_offset;
    }

    struct LoadArguments { U::FString slot; std::int32_t user{}; U::UObject* save{}; };
    struct SaveArguments { U::UObject* save; U::FString slot; std::int32_t user{}; std::uint8_t success{}; };

    struct StockLoadCall
    {
        U::UObject* receiver;
        U::UFunction* function;
        U::FObjectProperty* output;
        U::UClass* base;

        U::UObject* read(const std::wstring& slot) const
        {
            // The exact stock slot hook adds the selected campaign prefix.
            LoadArguments arguments{U::FString{slot}};
            receiver->ProcessEvent(function, &arguments);
            return output->GetObjectPropertyValue(output->ContainerPtrToValuePtr<void>(&arguments));
        }
    };

    std::optional<StockLoadCall> stock_loader(std::string_view& reason)
    {
        static U::FWeakObjectPtr receiver_cache, function_cache, save_type;
        auto* receiver = loaded<U::UObject>(receiver_cache, statics_path);
        auto* function = loaded<U::UFunction>(function_cache, load_slot_path);
        auto* base = loaded_class(save_type, STR("/Script/Engine.SaveGame"));
        if (!base || !stock_function(receiver, function, 3, sizeof(LoadArguments), sizeof(LoadArguments)))
        {
            reason = "host_save_generation_load_signature";
            return {};
        }
        auto* output = field<U::FObjectProperty>(function, STR("ReturnValue"));
        if (!slot_arguments(function, 0, offsetof(LoadArguments, slot), offsetof(LoadArguments, user)) ||
            !output || output != function->GetReturnProperty() || output->GetSize() != sizeof(U::UObject*) ||
            output->GetOffset_Internal() != offsetof(LoadArguments, save) || output->GetPropertyClass().Get() != base)
        {
            reason = "host_save_generation_load_fields";
            return {};
        }
        return StockLoadCall{receiver, function, output, base};
    }

    U::FBoolProperty* stock_bool_result(U::UFunction* function, int offset)
    {
        auto* value = field<U::FBoolProperty>(function, STR("ReturnValue"));
        return value && value == function->GetReturnProperty() && value->IsNativeBool() && value->GetByteOffset() == 0 &&
            value->GetSize() == sizeof(std::uint8_t) && value->GetOffset_Internal() == offset ? value : nullptr;
    }

    struct StockCaptureCalls
    {
        StockLoadCall load;
        U::UFunction* serialize;
        U::FBoolProperty* serialize_result;

        bool write(U::UObject* save, const std::wstring& slot) const
        {
            SaveArguments arguments{save, U::FString{slot}};
            load.receiver->ProcessEvent(serialize, &arguments);
            return serialize_result->GetPropertyValueInContainer(&arguments);
        }
    };

    std::optional<StockCaptureCalls> stock_capture_calls(std::string_view& reason)
    {
        const auto load = stock_loader(reason);
        if (!load) return {};
        static U::FWeakObjectPtr save_cache;
        auto* save = loaded<U::UFunction>(save_cache, save_slot_path);
        constexpr auto save_size = offsetof(SaveArguments, success) + sizeof(std::uint8_t);
        if (!stock_function(load->receiver, save, 4, save_size, sizeof(SaveArguments)))
        {
            reason = "host_save_capture_signature";
            return {};
        }
        auto* save_result = stock_bool_result(save, offsetof(SaveArguments, success));
        auto* profile = field<U::FObjectProperty>(save, STR("SaveGameObject"));
        if (!save_result || !profile || !profile->HasAnyPropertyFlags(U::CPF_Parm) ||
            profile->HasAnyPropertyFlags(U::CPF_OutParm | U::CPF_ReturnParm) || profile->GetSize() != sizeof(U::UObject*) ||
            profile->GetOffset_Internal() != offsetof(SaveArguments, save) || profile->GetPropertyClass().Get() != load->base ||
            !slot_arguments(save, 1, offsetof(SaveArguments, slot), offsetof(SaveArguments, user)))
        {
            reason = "host_save_capture_fields";
            return {};
        }
        return StockCaptureCalls{*load, save, save_result};
    }

    bool host_route_available()
    {
        return installed && !guest && !creating_guest && !guest_restored && !host_resume && !creator_save;
    }

    std::shared_ptr<const Route> host_route(std::string_view id)
    {
        std::scoped_lock lock{lifecycle};
        return selected && selected->id == id && host_route_available() ? selected : nullptr;
    }

    scope::HostGenerationResult load_generation(U::UWorld* world, std::string_view id, std::string_view generation)
    {
        if (!U::IsInGameThreadRaw() || !scope_id(id) || !generation_slot(generation))
            return {nullptr, "host_save_generation_invalid_scope"};
        const auto fields = guest_fields(world);
        if (!fields || !fields->at_title) return {nullptr, "host_save_generation_title_unavailable"};
        auto* previous = fields->current_save();
        if (!live(previous) || previous->GetClassPrivate() != fields->save_class)
            return {nullptr, "host_save_generation_previous_save_unavailable"};
        const auto lease = host_route(id);
        if (!lease) return {nullptr, "host_save_generation_route_unavailable"};
        const auto generation_name = RC::to_wstring(generation);
        const auto filename = attribute_path(lease->directory + generation_name + L".sav");
        const auto attributes = GetFileAttributesW(filename.c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)))
            return {nullptr, "host_save_generation_load_failed"};

        std::string_view reason;
        const auto load = stock_loader(reason);
        if (!load) return {nullptr, reason};
        const U::FWeakObjectPtr world_ref{world}, instance_ref{fields->instance}, previous_ref{previous};
        const auto scoped_slot = lease->prefix + generation_name;
        const ExplicitGenerationSlot prepared_slot{scoped_slot};
        auto* snapshot = load->read(scoped_slot);
        const auto current = guest_fields(U::Cast<U::UWorld>(world_ref.Get()));
        if (!current || !current->at_title || current->instance != instance_ref.Get() || current->save_class != fields->save_class ||
            previous_ref.Get() != previous || current->current_save() != previous || host_route(id) != lease)
            return {nullptr, "host_save_generation_scope_changed"};
        if (!live(snapshot) || snapshot == previous || snapshot->GetClassPrivate() != current->save_class)
            return {nullptr, "host_save_generation_load_failed"};
        return {snapshot, {}};
    }

    struct HostInventorySummary
    {
        std::int32_t seed, backpack, equipment;
        bool operator==(const HostInventorySummary&) const = default;
    };

    struct HostSaveSummary : HostInventorySummary
    {
        std::int32_t kept;
        bool extraction, bone_pile, lose_slot;
        bool operator==(const HostSaveSummary&) const = default;
    };

    std::optional<HostInventorySummary> host_inventory_summary(U::UObject* save)
    {
        auto* seed = field<U::FIntProperty>(save, STR("InstanceSeed"));
        auto* backpack = field<U::FArrayProperty>(save, STR("PlayerBackpack"));
        auto* equipment = field<U::FArrayProperty>(save, STR("PlayerEquipment"));
        if (!seed || !backpack || !equipment) return {};
        U::FScriptArrayHelper packed(backpack, backpack->ContainerPtrToValuePtr<void>(save));
        U::FScriptArrayHelper worn(equipment, equipment->ContainerPtrToValuePtr<void>(save));
        if (packed.Num() < 0 || worn.Num() < 0) return {};
        return HostInventorySummary{seed->GetPropertyValueInContainer(save), packed.Num(), worn.Num()};
    }

    std::optional<HostSaveSummary> host_summary(U::UObject* save)
    {
        const auto inventory = host_inventory_summary(save);
        auto* rules = field<U::FStructProperty>(save, STR("GameRules"));
        static U::FWeakObjectPtr rules_cache;
        auto* type = loaded<U::UScriptStruct>(rules_cache,
            STR("/Game/Classes/Libraries/Structs/GameMode_Rules_Struct.GameMode_Rules_Struct"));
        if (!inventory || !rules || !type || rules->GetStruct().Get() != type) return {};

        auto* extraction = field<U::FBoolProperty>(type, STR("ExtractionMode_45_FC0B60E8470417127E7367B262395F41"));
        auto* kept = field<U::FIntProperty>(type, STR("Items_KeptOnDeath_14_9602AB054254974168B43BB0C2924307"));
        auto* bone_pile = field<U::FBoolProperty>(type, STR("Drop_BonePile_43_877E5A2C4F77E5E91CB0ED82EBC3738D"));
        auto* lose_slot = field<U::FBoolProperty>(type, STR("LoseSlot_PerDeath_41_60DB8A134132D666D7FD9E9714F51A77"));
        if (!extraction || !kept || !bone_pile || !lose_slot) return {};
        const auto* settings = rules->ContainerPtrToValuePtr<void>(save);
        return HostSaveSummary{*inventory,
            kept->GetPropertyValueInContainer(settings), extraction->GetPropertyValueInContainer(settings),
            bone_pile->GetPropertyValueInContainer(settings), lose_slot->GetPropertyValueInContainer(settings)};
    }

    enum class CaptureOwner { native_resume, ordinary_host, resident_host };

    std::shared_ptr<const Route> capture_route(std::string_view id, U::UObject* instance, U::UObject* save,
        CaptureOwner owner)
    {
        std::scoped_lock lock{lifecycle};
        if (!selected || selected->id != id || !installed || guest || creating_guest || guest_restored) return nullptr;
        if (creator_save)
            return owner != CaptureOwner::native_resume && creator_save->host_adopted &&
                creator_save->owns(selected, instance, save) ? selected : nullptr;
        if (!host_resume) return owner == CaptureOwner::ordinary_host ? selected : nullptr;
        const auto resume_owner = owner == CaptureOwner::native_resume ? HostResumeOwner::private_proof : HostResumeOwner::ordinary_host;
        return host_resume->owner == resume_owner && host_resume->owns(selected, instance, save) ? selected : nullptr;
    }

    bool capture_phase(std::string_view map, CaptureOwner owner)
    {
        if (owner == CaptureOwner::native_resume) return true;
        namespace session = silverfish::session_observation;
        const auto phase = session::observe_phase({map, true, true, false, true, true});
        return phase && phase->scope.role == session::Role::host && phase->phase == session::Phase::hosting;
    }

    std::optional<bool> has_stashes(U::UObject* save)
    {
        auto* stashes = field<U::FArrayProperty>(save, STR("Stashes"));
        if (!stashes) return {};
        U::FScriptArrayHelper rows(stashes, stashes->ContainerPtrToValuePtr<void>(save));
        const auto count = rows.Num();
        return count >= 0 ? std::optional<bool>{count > 0} : std::nullopt;
    }

    std::string_view generation_path_problem(const std::wstring& path)
    {
        if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) return "host_save_capture_exists";
        return GetLastError() == ERROR_FILE_NOT_FOUND ? std::string_view{} : "host_save_capture_path_unavailable";
    }

    std::wstring creator_file(const CreatorSave& creator)
    {
        return attribute_path(creator.route->directory + creator.slot + L".sav");
    }

    bool regular_save_file(const std::wstring& path)
    {
        WIN32_FILE_ATTRIBUTE_DATA written{};
        return GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &written) &&
            !(written.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) &&
            (written.nFileSizeHigh || written.nFileSizeLow);
    }

    struct DetachedGuestHost
    {
        LocalPawn binding;
        std::shared_ptr<const Route> route;
    };

    std::optional<DetachedGuestHost> detached_guest_host(U::UWorld* world, U::UObject* controller, U::AActor* pawn,
        const U::UObject* expected_stock, std::string_view id)
    {
        if (!U::IsInGameThreadRaw() || !scope_id(id) || !world || !controller || !pawn || !expected_stock)
            return {};
        const auto binding = current_local_pawn(world, true);
        if (!binding || binding->controller != controller || binding->pawn != pawn) return {};
        auto* stock = binding->fields.current_save();
        if (!live(stock) || stock != expected_stock || stock->GetClassPrivate() != binding->fields.save_class ||
            binding->current_save() != stock) return {};
        auto route = capture_route(id, binding->fields.instance, stock, CaptureOwner::resident_host);
        if (!route) return {};
        return DetachedGuestHost{*binding, std::move(route)};
    }

    bool detached_guest_object(U::UObject* save, U::UClass* expected)
    {
        if (!live(save) || !expected || save->GetClassPrivate() != expected) return false;
        auto* outer = save->GetOuterPrivate();
        return live(outer) && outer->GetPathName() == STR("/Engine/Transient");
    }

    bool delete_creator_slot(const std::shared_ptr<const Route>& route, const std::wstring& slot)
    {
        struct DeleteArguments { U::FString slot; std::int32_t user{}; std::uint8_t success{}; };
        static U::FWeakObjectPtr receiver_cache, function_cache;
        auto* receiver = loaded<U::UObject>(receiver_cache, statics_path);
        auto* function = loaded<U::UFunction>(function_cache, STR("/Script/Engine.GameplayStatics:DeleteGameInSlot"));
        constexpr auto minimum = offsetof(DeleteArguments, success) + sizeof(std::uint8_t);
        if (!stock_function(receiver, function, 3, minimum, sizeof(DeleteArguments)) ||
            !slot_arguments(function, 0, offsetof(DeleteArguments, slot), offsetof(DeleteArguments, user))) return false;
        auto* result = stock_bool_result(function, offsetof(DeleteArguments, success));
        if (!result) return false;
        const auto exact_slot = route->prefix + slot;
        const ExplicitGenerationSlot explicit_slot{exact_slot};
        DeleteArguments arguments{U::FString{exact_slot}};
        receiver->ProcessEvent(function, &arguments);
        return result->GetPropertyValueInContainer(&arguments);
    }

    void route(U::UnrealScriptFunctionCallableContext& context, U::FStrProperty* property, bool directory)
    {
        const auto current = current_route();
        if (!current) return;

        auto& frame = context.TheStack;
        auto* value = property->HasAnyPropertyFlags(U::CPF_OutParm)
            ? (frame.OutParms() ? U::FindOutParamValueAddress(frame, property) : nullptr)
            : (frame.Locals() ? property->ContainerPtrToValuePtr<void>(frame.Locals()) : nullptr);
        if (!value) return;

        const auto& field = property->GetPropertyValue(value);
        const std::wstring_view text{*field, static_cast<std::size_t>(field.Len())};
        if (directory)
        {
            const auto path = normalize(text);
            if (path == current->raw_root || path == current->absolute_root)
                property->SetPropertyValue(value, U::FString{current->directory});
            return;
        }

        // An explicit native generation call already carries the exact private
        // name. Preserve that name even if a teardown changed the active route.
        if (!explicit_generation_slot.empty() && text == explicit_generation_slot) return;

        // Config is the stock global settings slot. Keep it outside a campaign.
        if (std::ranges::equal(text, std::wstring_view{L"config"}, {}, lower_ascii)) return;
        auto result = current->prefix;
        result.append(invalid_slot(text) ? std::wstring_view{L"|InvalidSaveSlot"} : text);
        property->SetPropertyValue(value, U::FString{result});
    }

    void remove_hooks()
    {
        for (auto& hook : hooks)
        {
            if (auto* function = U::Cast<U::UFunction>(hook.function.Get()); function && hook.callback != U::InvalidCallbackId)
                function->UnregisterHook(hook.callback);
            hook = {};
        }
        installed = false;
    }

    bool install_hooks()
    {
        if (installed) return true;
        if (!U::UnrealInitializer::ShouldUseHashTables()) return false;

        std::array<U::UFunction*, targets.size()> functions{};
        std::array<U::FStrProperty*, targets.size()> inputs{};
        // Qualify every route before attaching any callback or allowing a scope
        // to become active. A partly routed save surface can touch solo files.
        for (std::size_t index = 0; index < targets.size(); ++index)
        {
            const auto& target = targets[index];
            auto* function = U::Cast<U::UFunction>(U::FUObjectHashTables::StaticFindObjectByPath(nullptr, target.path, false, true));
            if (!function || function->IsUnreachable() || !function->HasAllFunctionFlags(U::FUNC_Native | U::FUNC_Static) ||
                !function->GetFunc() || function->GetFunc() == U::UObject::ProcessInternalInternal.get_function_address()) return false;
            auto* property = input(function, target.parameter);
            if (!property || (!target.directory && property->GetFName() != U::FName{slot_name, U::FNAME_Find})) return false;
            functions[index] = function;
            inputs[index] = property;
        }
        try
        {
            for (std::size_t index = 0; index < targets.size(); ++index)
            {
                const auto callback = functions[index]->RegisterPreHook(
                    [property = inputs[index], directory = targets[index].directory](U::UnrealScriptFunctionCallableContext& context, void*) {
                        route(context, property, directory);
                    });
                if (callback == U::InvalidCallbackId)
                {
                    remove_hooks();
                    return false;
                }
                hooks[index] = {functions[index], callback};
            }
        }
        catch (...)
        {
            remove_hooks();
            return false;
        }
        installed = true;
        return true;
    }

    std::string_view stack_id(lua_State* stack, int index, int count)
    {
        if (lua_gettop(stack) != count || lua_type(stack, index) != LUA_TSTRING) return {};
        std::size_t length{};
        const auto* data = lua_tolstring(stack, index, &length);
        return {data, length};
    }

    template <typename Wrapper>
    auto wrapped(const Lua& lua, int index, const char* type)
    {
        using Object = decltype(lua.get_userdata<Wrapper>(index, true).get_remote_cpp_object());
        auto* stack = lua.get_lua_state();
        if (!luaL_testudata(stack, index, type)) return Object{};
        lua_getfield(stack, index, "IsValid");
        if (!lua_iscfunction(stack, -1))
        {
            lua_pop(stack, 1);
            return Object{};
        }
        lua_pushvalue(stack, index);
        const bool valid = lua_pcall(stack, 1, 1, 0) == LUA_OK && lua_toboolean(stack, -1);
        lua_pop(stack, 1);
        return valid ? lua.get_userdata<Wrapper>(index, true).get_remote_cpp_object() : Object{};
    }

    int lua_prepare_guest(const Lua& lua)
    {
        if (!U::IsInGameThreadRaw()) return 0;
        auto* stack = lua.get_lua_state();
        const auto id = stack_id(stack, 2, 2);
        std::string_view reason = "guest_save_invalid_scope_id";
        bool created{};
        auto* save = scope_id(id) ? prepare_guest(wrapped<RC::LuaType::UWorld>(lua, 1, "UWorld"), id, reason, created) : nullptr;
        if (!save)
        {
            lua_pushnil(stack);
            lua_pushlstring(stack, reason.data(), reason.size());
            return 2;
        }
        RC::LuaType::auto_construct_object(lua, save);
        lua_pushboolean(stack, created);
        return 2;
    }

    int lua_rebind_guest(const Lua& lua)
    {
        auto* stack = lua.get_lua_state();
        if (!U::IsInGameThreadRaw() || lua_gettop(stack) != 5 ||
            !lua_isinteger(stack, 3) || !lua_isinteger(stack, 4) || !lua_isinteger(stack, 5)) return 0;
        const auto id = stack_id(stack, 2, 5);
        const auto pawn = static_cast<std::uintptr_t>(lua_tointeger(stack, 3));
        const auto controller = static_cast<std::uintptr_t>(lua_tointeger(stack, 4));
        const auto save = static_cast<std::uintptr_t>(lua_tointeger(stack, 5));
        const auto binding = scope_id(id) && pawn && controller && save
            ? current_local_pawn(wrapped<RC::LuaType::UWorld>(lua, 1, "UWorld"), false) : std::nullopt;
        scope::GuestGenerationResult result{nullptr, "guest_arrival_pawn"};
        if (binding && reinterpret_cast<std::uintptr_t>(binding->pawn) == pawn &&
            reinterpret_cast<std::uintptr_t>(binding->controller) == controller)
        {
            std::scoped_lock lock{lifecycle};
            if (owns_guest_view(binding->fields, id, reinterpret_cast<const U::UObject*>(save)))
                result = bind_guest_locked(*binding);
            else result.reason = "guest_save_route_unavailable";
        }
        lua_pushboolean(stack, result.save != nullptr);
        if (result.save) return 1;
        lua_pushlstring(stack, result.reason.data(), result.reason.size());
        return 2;
    }

    int lua_stage_guest_world(const Lua& lua)
    {
        auto* stack = lua.get_lua_state();
        const auto reply = [stack](std::string_view status) {
            lua_pushlstring(stack, status.data(), status.size());
            return 1;
        };
        if (!U::IsInGameThreadRaw() || lua_gettop(stack) != 10 || !lua_isinteger(stack, 8) ||
            !lua_isinteger(stack, 9))
            return reply("guest_world_start_values");
        const auto id = stack_id(stack, 4, 10);
        const auto session = stack_id(stack, 5, 10);
        const auto visit = stack_id(stack, 6, 10);
        const auto map = stack_id(stack, 7, 10);
        const auto seed = lua_tointeger(stack, 8);
        const auto milliseconds = lua_tointeger(stack, 9);
        const auto int32 = [](lua_Integer value) {
            return value >= (std::numeric_limits<std::int32_t>::min)() &&
                value <= (std::numeric_limits<std::int32_t>::max)();
        };
        if (!scope_id(id) || !scope_id(session) || !scope_id(visit) || !silverfish::world_path::package(map) ||
            map == "/Game/Classes/Maps/MainMenu_P" || !int32(seed) ||
            milliseconds <= 0 || milliseconds > fresh::max_guest_milliseconds)
            return reply("guest_world_start_values");
        fresh::StaticSeed static_seed;
        if (lua_isinteger(stack, 10))
        {
            const auto value = lua_tointeger(stack, 10);
            if (!int32(value)) return reply("guest_world_start_static_seed");
            static_seed.emplace(static_cast<std::int32_t>(value));
        }
        else if (stack_id(stack, 10, 10) == "-") static_seed.emplace(std::nullopt);
        else if (!lua_isnil(stack, 10)) return reply("guest_world_start_static_seed");
        auto* world = wrapped<RC::LuaType::UWorld>(lua, 1, "UWorld");
        auto* controller = wrapped<RC::LuaType::AActor>(lua, 2, "AActor");
        auto* save = wrapped<RC::LuaType::UObject>(lua, 3, "UObject");
        if (!world || !controller || !save) return reply("guest_world_start_title");
        std::shared_ptr<const Route> lease;
        {
            std::scoped_lock lock{lifecycle};
            if (!selected || selected->id != id || !guest || guest->save.Get() != save)
                return reply("guest_world_start_scope");
            lease = selected;
        }
        const scope::GuestStart start{session, visit, map, static_cast<std::int32_t>(seed), milliseconds, static_seed};
        const auto result = project_guest_start(world, controller, save, lease, start);
        reply(result.status);
        if (result.status != "applied" || !result.previous_step) return 1;
        lua_pushnumber(stack, *result.previous_step);
        return 2;
    }

    int reply_guest_owner(lua_State* stack, const scope::TitleResult& outcome)
    {
        lua_pushboolean(stack, outcome.accepted);
        if (outcome.accepted) return 1;
        lua_pushlstring(stack, outcome.message.data(), outcome.message.size());
        return 2;
    }

    int lua_begin_resident_guest(const Lua& lua)
    {
        auto* stack = lua.get_lua_state();
        const auto unavailable = scope::TitleResult{false, false, "The stock guest travel request is unavailable"};
        if (!U::IsInGameThreadRaw() || !silverfish::native_title_startup::observes_session_travel() ||
            lua_gettop(stack) != 9 || !lua_isinteger(stack, 8) || !lua_isboolean(stack, 9))
            return reply_guest_owner(stack, unavailable);
        const auto id = stack_id(stack, 4, 9);
        const auto session = stack_id(stack, 5, 9);
        const auto visit = stack_id(stack, 6, 9);
        const auto map = stack_id(stack, 7, 9);
        const auto port = lua_tointeger(stack, 8);
        if (!scope_id(id) || !scope_id(session) || !scope_id(visit) || !silverfish::world_path::package(map) ||
            port <= 0 || port > 65535)
            return reply_guest_owner(stack, {false, false, "The authenticated co-op guest visit is invalid"});

        const auto input = title::Input{wrapped<RC::LuaType::UWorld>(lua, 1, "UWorld"),
            wrapped<RC::LuaType::AActor>(lua, 2, "AActor"), title::Phase::ready};
        auto* profile = wrapped<RC::LuaType::UObject>(lua, 3, "UObject");
        if (!input.world || !input.controller || !profile) return reply_guest_owner(stack, unavailable);
        std::optional<GuestStartLease> staged;
        if (lua_toboolean(stack, 9))
        {
            std::scoped_lock lock{lifecycle};
            if (!selected || selected->id != id || !guest || guest->save.Get() != profile || !guest->start ||
                guest->start->session != session || guest->start->visit != visit || guest->start->map != map)
                return reply_guest_owner(stack, {false, false, "The staged guest world start did not match the visit"});
            staged = guest->start;
        }
        std::optional<scope::GuestStart> start;
        if (staged)
            start.emplace(scope::GuestStart{staged->session, staged->visit, staged->map,
                staged->seed, staged->milliseconds, staged->static_seed});
        return reply_guest_owner(stack, guest_join::begin_ordinary(input, id, session, visit, map,
            static_cast<std::uint16_t>(port), profile, start));
    }

    template <bool finish>
    int lua_return_resident_guest(const Lua& lua)
    {
        auto* stack = lua.get_lua_state();
        const auto id = stack_id(stack, 3, 3);
        if (!U::IsInGameThreadRaw() || !scope_id(id))
            return reply_guest_owner(stack, {false, false, "The co-op save scope did not match"});
        const auto input = title::Input{wrapped<RC::LuaType::UWorld>(lua, 1, "UWorld"),
            wrapped<RC::LuaType::AActor>(lua, 2, "AActor"), title::Phase::ready};
        if (!input.world || !input.controller)
            return reply_guest_owner(stack, {false, false, "The current co-op guest is unavailable"});
        if constexpr (finish) return reply_guest_owner(stack, guest_join::finish_ordinary(input, id));
        else return reply_guest_owner(stack, guest_join::return_ordinary(input.world, input, id));
    }

    int lua_restore_guest(const Lua& lua)
    {
        if (!U::IsInGameThreadRaw()) return 0;
        auto* stack = lua.get_lua_state();
        const auto id = stack_id(stack, 2, 2);
        std::string_view reason = "guest_save_invalid_scope_id";
        const auto fields = scope_id(id) ? guest_fields(wrapped<RC::LuaType::UWorld>(lua, 1, "UWorld"), &reason) : std::nullopt;
        bool restored{}, mutated{};
        if (fields)
        {
            std::scoped_lock lock{lifecycle};
            restored = restore_guest_locked(*fields, id, reason, mutated);
        }
        lua_pushboolean(stack, restored);
        if (restored) return 1;
        lua_pushlstring(stack, reason.data(), reason.size());
        return 2;
    }

    int push_text(lua_State* stack, std::string_view result)
    {
        if (result.empty()) return 0;
        lua_pushlstring(stack, result.data(), result.size());
        return 1;
    }

    std::string_view select(std::string_view id, U::UWorld* world = nullptr, U::UObject* instance = nullptr)
    {
        if (!scope_id(id)) return "Expected a co-op save scope ID";
        std::uint64_t before{};
        {
            std::scoped_lock lock{lifecycle};
            if (selected) return "Release the current co-op save scope first";
            if (!release_retired_guest()) return "The previous co-op guest save could not be released";
            bool restored{};
            if (!restore_host_locked(nullptr, restored)) return "The previous co-op host save could not be released";
            if (!restore_creator_view_locked(nullptr, restored)) return "The previous co-op creator save could not be released";
            before = generation;
        }

        const U::FWeakObjectPtr world_ref{world}, instance_ref{instance};
        std::string_view error;
        const auto paths = title::resolve_save_routing_paths(id, error);
        if (!paths) return error;
        auto route = std::make_shared<const Route>(Route{std::string{id}, L"SilverfishCoop/" + RC::to_wstring(id) + L"/",
            RC::to_wstring(paths->directory) + L"/", normalize(RC::to_wstring(paths->raw_root)),
            normalize(RC::to_wstring(paths->absolute_root))});
        if (world)
        {
            if (world_ref.Get() != world || instance_ref.Get() != instance) return title_required;
            const auto current = save_world(world);
            if (!current || !current->at_title || current->instance != instance) return title_required;
        }

        std::scoped_lock lock{lifecycle};
        if (generation != before) return "The co-op save scope changed during selection";
        if (selected) return "Release the current co-op save scope first";
        if (!install_hooks()) return {};
        selected = std::move(route);
        guest_restored = false;
        return "selected";
    }

    int lua_select(const Lua& lua)
    {
        if (!U::IsInGameThreadRaw()) return 0;
        auto* stack = lua.get_lua_state();
        return push_text(stack, select(stack_id(stack, 1, 1)));
    }

    bool release_locked(std::string_view id)
    {
        if (!selected || selected->id != id || creating_guest || guest || host_resume || creator_save) return false;
        selected.reset();
        ++generation;
        return true;
    }

    int lua_release(const Lua& lua)
    {
        if (!U::IsInGameThreadRaw()) return 0;
        auto* stack = lua.get_lua_state();
        const auto id = stack_id(stack, 1, 1);
        bool released{};
        {
            std::scoped_lock lock{lifecycle};
            released = release_locked(id);
        }
        lua_pushboolean(stack, released);
        return 1;
    }

    int lua_selected(const Lua& lua)
    {
        if (!U::IsInGameThreadRaw()) return 0;
        const auto route = current_route();
        return route ? push_text(lua.get_lua_state(), route->id) : 0;
    }
}

scope::TitleResult scope::select_at_title(U::UWorld* world, std::string_view id)
{
    if (!U::IsInGameThreadRaw()) return {false, false, title_required};
    const auto current = save_world(world);
    if (!current || !current->at_title) return {false, false, title_required};
    const auto result = select(id, world, current->instance);
    if (result == "selected") return {true, true, "selected co-op save scope"};
    return {false, false, result.empty() ? "Stock co-op save routing is unavailable" : result};
}

scope::TitleResult scope::release_at_title(U::UWorld* world, U::UObject* controller, std::string_view id)
{
    if (!U::IsInGameThreadRaw()) return {false, false, title_required};
    if (!scope_id(id)) return {false, false, scope_mismatch};
    const title::Input input{world, controller, title::Phase::ready};
    const auto report = title::observe(input);
    if (!report || !report->ready()) return {false, false, title_required};

    bool mutated{};
    {
        std::scoped_lock lock{lifecycle};
        if (!selected || selected->id != id || creating_guest) return {false, false, scope_mismatch};
        if (guest)
        {
            std::string_view reason;
            const auto fields = guest_fields(world, &reason);
            if (!fields || !restore_guest_locked(*fields, id, reason, mutated)) return {false, mutated, reason};
        }
        if (host_resume)
        {
            const auto fields = guest_fields(world);
            if (!fields || host_resume->route != selected || !restore_host_locked(fields->instance, mutated))
                return {false, mutated, "The co-op host save could not be restored"};
        }
        if (creator_save)
        {
            const auto fields = guest_fields(world);
            // A guest creator must clean its exact transient file while it
            // still owns the editor. A direct scope release cannot skip that.
            if (!fields || creator_save->route != selected || creator_save->mode != CreatorMode::host ||
                !restore_creator_view_locked(fields->instance, mutated))
                return {false, mutated, "The co-op creator save could not be restored"};
        }
        if (!release_locked(id)) return {false, mutated, scope_mismatch};
    }

    const auto error = title::refresh_singleplayer(input);
    return error.empty() ? TitleResult{true, true, "released co-op save scope"} : TitleResult{false, true, error};
}

scope::TitleResult scope::prepare_creator_save(U::UWorld* world, U::UObject* controller, std::string_view id,
    std::string_view slot, CreatorMode mode)
{
    const auto refused = [](std::string_view reason) { return TitleResult{false, false, reason}; };
    const std::string_view prefix = mode == CreatorMode::host ? "SFCoopLive_" : "SFCoopGuestCreator_";
    if (!U::IsInGameThreadRaw() || !scope_id(id) || !slot.starts_with(prefix) || !hex_token(slot.substr(prefix.size())))
        return refused("creator_save_request");
    const auto observed = title::observe(title::Input{world, controller, title::Phase::ready});
    const auto fields = guest_fields(world);
    if (!observed || !observed->ready() || !fields || !fields->at_title) return refused("creator_save_title");
    auto* previous = fields->current_save();
    if (previous && (!live(previous) || previous->GetClassPrivate() != fields->save_class))
        return refused("creator_save_previous_view");

    std::scoped_lock lock{lifecycle};
    if (!selected || selected->id != id || !host_route_available()) return refused("creator_save_scope");
    const auto directory = attribute_path(selected->directory.substr(0, selected->directory.size() - 1));
    const auto attributes = GetFileAttributesW(directory.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES || !(attributes & FILE_ATTRIBUTE_DIRECTORY) ||
        (attributes & FILE_ATTRIBUTE_REPARSE_POINT)) return refused("creator_save_private_directory");

    auto prepared = CreatorSave{selected, fields->instance, world, {}, previous,
        RC::to_wstring(slot), std::wstring{fields->current_slot()}, fields->current_autosave(), false, false, mode};
    if (!generation_path_problem(creator_file(prepared)).empty()) return refused("creator_save_working_slot_exists");
    if (previous && !reference_save(fields->instance, previous, true, &prepared.owns_previous_reference))
        return refused("creator_save_previous_reference");
    creator_save.emplace(std::move(prepared));
    return {true, true, "creator save reserved"};
}

std::optional<scope::CreatorView> scope::claim_creator_save(U::UWorld* source, std::string_view id)
{
    if (!U::IsInGameThreadRaw()) return {};
    const auto fields = guest_fields(source);
    if (!fields || !fields->at_title) return {};
    auto* save = fields->current_save();
    std::scoped_lock lock{lifecycle};
    if (!selected || selected->id != id || !creator_save || creator_save->route != selected ||
        creator_save->source.Get() != source || creator_save->instance.Get() != fields->instance ||
        creator_save->save.Get() || !live(save) || save->GetClassPrivate() != fields->save_class ||
        save == creator_save->previous_save.Get()) return {};
    creator_save->save = save;
    if (!reference_save(fields->instance, save, true, &creator_save->owns_save_reference)) return {};
    fields->slot->SetPropertyValueInContainer(fields->instance, U::FString{creator_save->slot});
    if (fields->current_save() != save || fields->current_slot() != creator_save->slot) return {};
    return CreatorView{fields->instance, save};
}

std::optional<scope::CreatorView> scope::observe_creator_save(U::UWorld* world, std::string_view id)
{
    if (!U::IsInGameThreadRaw()) return {};
    const auto stock = save_world(world, nullptr, true, true);
    const auto fields = stock ? save_fields(*stock, nullptr) : std::nullopt;
    if (!fields) return {};
    std::scoped_lock lock{lifecycle};
    auto* save = creator_save ? creator_save->save.Get() : nullptr;
    if (!selected || selected->id != id || !creator_save || creator_save->route != selected ||
        creator_save->instance.Get() != fields->instance || !live(save) || fields->current_save() != save ||
        fields->current_slot() != creator_save->slot) return {};
    return CreatorView{fields->instance, save};
}

bool scope::creator_save_written(U::UWorld* world, std::string_view id, std::string_view level)
{
    const auto observed = observe_creator_save(world, id);
    if (!observed) return false;
    auto* field_level = field<U::FStrProperty>(observed->save, STR("Level"));
    if (!field_level || RC::to_string(view(field_level->GetPropertyValueInContainer(observed->save))) != level) return false;
    std::scoped_lock lock{lifecycle};
    return creator_save && creator_save->route == selected && creator_save->save.Get() == observed->save &&
        regular_save_file(creator_file(*creator_save));
}

std::optional<scope::CreatorView> scope::adopt_creator_host_save(U::UWorld* world, U::UObject* controller,
    U::AActor* pawn, std::string_view id, std::string_view slot, const U::UObject* expected_save)
{
    if (!U::IsInGameThreadRaw() || !controller || !pawn || !expected_save) return {};
    const auto local = current_local_pawn(world, true);
    if (!local || local->controller != controller || local->pawn != pawn ||
        local->fields.current_save() != expected_save || local->current_save() != expected_save) return {};

    std::scoped_lock lock{lifecycle};
    if (!selected || selected->id != id || !creator_save || creator_save->mode != CreatorMode::host ||
        creator_save->host_adopted || !creator_save->owns(selected, local->fields.instance, expected_save) ||
        creator_save->slot != RC::to_wstring(slot) || local->fields.current_slot() != creator_save->slot ||
        !regular_save_file(creator_file(*creator_save))) return {};

    // Transfer use of the same save and its references. The existing route
    // holds the prior stock view until the host returns to the title.
    creator_save->host_adopted = true;
    return CreatorView{local->fields.instance, local->fields.current_save()};
}

scope::TitleResult scope::restore_creator_save(U::UWorld* world, std::string_view id)
{
    if (!U::IsInGameThreadRaw()) return {false, false, "creator_save_thread"};
    const auto current = save_world(world, nullptr, false, true);
    if (!current || (!current->at_title && current->driver)) return {false, false, "creator_save_return_world"};
    std::shared_ptr<const Route> route;
    std::wstring slot, file;
    {
        std::scoped_lock lock{lifecycle};
        if (!selected || selected->id != id || !creator_save || creator_save->route != selected ||
            creator_save->instance.Get() != current->instance || (!current->at_title && creator_save->mode != CreatorMode::guest))
            return {false, false, "creator_save_return_scope"};
        route = selected;
        if (creator_save->mode == CreatorMode::guest)
        {
            slot = creator_save->slot;
            file = creator_file(*creator_save);
        }
    }
    bool mutated{};
    if (!file.empty() && !generation_path_problem(file).empty())
    {
        if (!regular_save_file(file) || !delete_creator_slot(route, slot) || !generation_path_problem(file).empty())
            return {false, false, "creator_save_transient_delete"};
        mutated = true;
    }
    std::scoped_lock lock{lifecycle};
    if (selected != route || !creator_save || creator_save->route != route ||
        !restore_creator_view_locked(current->instance, mutated)) return {false, mutated, "creator_save_restore"};
    return {true, mutated, "creator save restored"};
}

scope::GuestGenerationResult scope::prepare_guest_start(U::UWorld* world, U::UObject* title_controller,
    std::string_view id, const GuestStart& start)
{
    return prepare_guest_for_visit(world, title_controller, id, &start, false);
}

scope::GuestGenerationResult scope::prepare_ordinary_guest(U::UWorld* world, U::UObject* title_controller,
    std::string_view id, const std::optional<GuestStart>& start)
{
    return prepare_guest_for_visit(world, title_controller, id, start ? &*start : nullptr, true);
}

std::optional<scope::GuestObservation> scope::observe_ordinary_guest(U::UWorld* world, std::string_view id)
{
    if (!U::IsInGameThreadRaw() || !scope_id(id)) return {};
    const auto fields = guest_fields(world);
    if (!fields) return {};
    const auto local = fields->at_title ? std::optional<LocalPawn>{} : current_local_pawn(world, false);
    std::scoped_lock lock{lifecycle};
    auto* save = guest ? guest->save.Get() : nullptr;
    if (!owns_guest_view(*fields, id, save) || guest->previous_save.Get() == save || !fields->installed(save, guest->slot) ||
        (!fields->at_title && (!local || local->fields.instance != fields->instance || local->current_save() != save)))
        return {};
    return GuestObservation{fields->instance, save};
}

scope::GuestGenerationResult scope::bind_arrived_guest(U::UWorld* world, U::UObject* local_controller,
    U::AActor* expected_pawn, std::string_view id, const GuestStart& start)
{
    if (!U::IsInGameThreadRaw() || !local_controller || !expected_pawn) return {nullptr, "guest_arrival_scope"};
    const auto binding = current_local_pawn(world, false);
    if (!binding || binding->controller != local_controller || binding->pawn != expected_pawn || !world_matches_map(world, start.map))
        return {nullptr, "guest_arrival_pawn"};
    std::scoped_lock lock{lifecycle};
    if (!selected || selected->id != id || !guest || !guest->start || !guest->start->matches(start) ||
        guest->instance.Get() != binding->fields.instance) return {nullptr, "guest_arrival_start"};
    return bind_guest_locked(*binding);
}

bool scope::guest_view_matches(U::UWorld* world, std::string_view id, const U::UObject* expected_save)
{
    if (!U::IsInGameThreadRaw() || !expected_save) return false;
    const auto binding = current_local_pawn(world, false);
    if (!binding) return false;
    std::scoped_lock lock{lifecycle};
    if (!owns_guest_view(binding->fields, id, expected_save) || !guest->start ||
        !world_matches_map(world, guest->start->map)) return false;
    auto* save = guest->save.Get();
    return binding->fields.installed(save, guest->slot) && binding->current_save() == save;
}

bool scope::guest_prepared_at_title(U::UWorld* world, std::string_view id, const U::UObject* expected_save)
{
    if (!U::IsInGameThreadRaw() || !expected_save) return false;
    const auto fields = guest_fields(world);
    if (!fields || !fields->at_title) return false;
    std::scoped_lock lock{lifecycle};
    return owns_guest_view(*fields, id, expected_save) && guest->previous_save.Get() != expected_save &&
        fields->installed(guest->save.Get(), guest->slot);
}

bool scope::guest_owned_at_title(U::UWorld* world, std::string_view id, const U::UObject* expected_save)
{
    if (!U::IsInGameThreadRaw() || !expected_save) return false;
    const auto fields = guest_fields(world);
    if (!fields || !fields->at_title) return false;
    std::scoped_lock lock{lifecycle};
    return owns_guest_view(*fields, id, expected_save);
}

scope::GuestGenerationResult scope::bind_prepared_guest(U::UWorld* world, U::UObject* controller,
    U::AActor* pawn, std::string_view id, const U::UObject* expected_save)
{
    if (!U::IsInGameThreadRaw() || !controller || !pawn || !expected_save) return {nullptr, "guest_arrival_scope"};
    const auto binding = current_local_pawn(world, false);
    if (!binding || binding->controller != controller || binding->pawn != pawn) return {nullptr, "guest_arrival_pawn"};
    std::scoped_lock lock{lifecycle};
    if (!owns_guest_view(binding->fields, id, expected_save)) return {nullptr, "guest_save_route_unavailable"};
    return bind_guest_locked(*binding);
}

bool scope::prepared_guest_matches(U::UWorld* world, std::string_view id, const U::UObject* expected_save)
{
    if (!U::IsInGameThreadRaw() || !expected_save) return false;
    const auto binding = current_local_pawn(world, false);
    if (!binding) return false;
    std::scoped_lock lock{lifecycle};
    return owns_guest_view(binding->fields, id, expected_save) &&
        binding->fields.installed(guest->save.Get(), guest->slot) && binding->current_save() == expected_save;
}

scope::HostPreparationResult scope::prepare_host_generation(U::UWorld* world, U::UObject* controller,
    std::string_view id, std::string_view generation, std::optional<double> carry)
{
    if (!U::IsInGameThreadRaw() || !scope_id(id) || !generation_slot(generation))
        return {{}, "host_save_generation_invalid_scope"};
    const auto fields = host_restore_fields(world, controller);
    auto* previous = fields ? fields->current_save() : nullptr;
    if (!fields || !live(previous) || previous->GetClassPrivate() != fields->save_class)
        return {{}, "The staged title menu does not have a canonical stock save"};
    const auto lease = host_route(id);
    if (!lease) return {{}, "host_save_generation_route_unavailable"};

    auto* instance = fields->instance;
    const std::wstring slot{fields->current_slot()};
    const auto old_autosave = fields->current_autosave();
    const auto old_carry = carry ? stock_eather_field(instance).read(instance) : std::nullopt;
    if (carry && (!valid_eather_carry(*carry) || !old_carry))
        return {{}, "The stock Eather carry from the co-op save is invalid"};

    const U::FWeakObjectPtr world_ref{world}, controller_ref{controller}, instance_ref{instance}, prior_ref{previous};
    const auto loaded = load_generation(world, id, generation);
    if (!loaded.save) return {{}, loaded.reason};
    if (world_ref.Get() != world || controller_ref.Get() != controller ||
        instance_ref.Get() != instance || prior_ref.Get() != previous)
        return {{}, "host_save_generation_scope_changed"};
    const auto current = host_restore_fields(world, controller);
    const auto eather = stock_eather_field(instance);
    const auto inventory = host_inventory_summary(loaded.save);
    if (!inventory) return {{}, "The canonical stock save summary is unavailable"};

    std::scoped_lock lock{lifecycle};
    if (!current || current->instance != instance || current->save_class != fields->save_class ||
        !live(loaded.save) || loaded.save->GetClassPrivate() != current->save_class || loaded.save == previous ||
        current->current_save() != previous || current->current_slot() != slot ||
        current->current_autosave() != old_autosave || (old_carry && eather.read(instance) != old_carry) ||
        selected != lease || !host_route_available())
        return {{}, "host_save_generation_scope_changed"};

    const auto rollback = [&](std::string_view reason) -> HostPreparationResult {
        current->autosave->SetPropertyValueInContainer(instance, old_autosave);
        if (old_carry) eather.write(instance, *old_carry);
        current->set_save(previous);
        if (current->current_save() != previous || current->current_autosave() != old_autosave ||
            (old_carry && eather.read(instance) != old_carry))
            return {{}, "host_save_generation_rollback_failed"};
        return {{}, reason};
    };
    // GameInstance's stock property holds the SaveGame through ordinary travel.
    current->set_save(loaded.save);
    if (current->current_save() != loaded.save)
        return rollback("Stock GameInstance did not retain the loaded co-op save");
    if (carry)
    {
        eather.write(instance, *carry);
        if (eather.read(instance) != carry) return rollback("The stock Eather carry did not survive restore");
    }
    current->autosave->SetPropertyValueInContainer(instance, false);
    if (current->current_autosave())
        return rollback("The isolated co-op restore could not disable stock transition autosave");
    return {HostPreparation{instance, loaded.save, inventory->seed, inventory->backpack, inventory->equipment, carry}, {}};
}

static scope::HostPreparationResult prepare_host_resume_lease(U::UWorld* world, U::UObject* controller,
    std::string_view id, std::string_view generation, HostResumeOwner owner, std::optional<double> carry)
{
    if (!U::IsInGameThreadRaw()) return {{}, "host_save_resume_title_unavailable"};
    const bool ordinary = owner == HostResumeOwner::ordinary_host;
    const auto title_fields = [&] { return ordinary ? host_restore_fields(world, controller) : guest_fields(world); };
    const auto fields = title_fields();
    const auto lease = host_route(id);
    if (!fields || !fields->at_title || !fields->travel_step || !lease) return {{}, "host_save_resume_title_unavailable"};
    auto* instance = fields->instance;
    auto* previous = fields->current_save();
    const std::wstring slot{fields->current_slot()};
    const auto autosave = fields->current_autosave();
    const auto step = fields->travel_step->GetPropertyValueInContainer(instance);
    if (!std::isfinite(step)) return {{}, "host_save_resume_travel_step_unavailable"};
    const auto old_carry = carry ? stock_eather_field(instance).read(instance) : std::nullopt;
    if (carry && (!valid_eather_carry(*carry) || !old_carry))
        return {{}, "The stock Eather carry from the co-op save is invalid"};
    const U::FWeakObjectPtr world_ref{world}, controller_ref{controller}, instance_ref{instance}, previous_ref{previous};
    const auto load = load_generation(world, id, generation);
    if (!load.save) return {{}, load.reason};
    if (world_ref.Get() != world || instance_ref.Get() != instance || previous_ref.Get() != previous ||
        (ordinary && controller_ref.Get() != controller))
        return {{}, "host_save_resume_scope_changed"};

    const auto current = title_fields();
    const auto inventory = ordinary ? host_inventory_summary(load.save) : std::optional{HostInventorySummary{}};
    if (!inventory) return {{}, "The canonical stock save summary is unavailable"};
    const auto eather = carry ? stock_eather_field(instance) : EatherField{};
    std::scoped_lock lock{lifecycle};
    if (!current || !current->at_title || !current->travel_step || current->instance != instance ||
        current->travel_step->GetPropertyValueInContainer(instance) != step ||
        current->current_save() != previous || current->current_slot() != slot || current->current_autosave() != autosave ||
        (carry && eather.read(instance) != old_carry) ||
        selected != lease || !host_route_available() ||
        !live(load.save) || load.save->GetClassPrivate() != current->save_class)
        return {{}, "host_save_resume_scope_changed"};

    host_resume.emplace(HostResume{lease, instance, load.save, previous, slot, step, autosave, owner, old_carry, carry});
    const auto refuse = [instance](std::string_view reason) -> scope::HostPreparationResult {
        bool restored{};
        if (!restore_host_locked(instance, restored)) return {{}, "host_save_resume_rollback_failed"};
        return {{}, reason};
    };
    if (!reference_save(instance, previous, true, &host_resume->owns_previous_reference) ||
        !reference_save(instance, load.save, true, &host_resume->owns_save_reference))
        return refuse("host_save_resume_reference_failed");
    // Keep the exact previous Save and the loaded generation alive until
    // this title owns neither the pending travel nor its active host scope.
    current->set_save(load.save);
    if (current->current_save() != load.save) return refuse("host_save_resume_install_readback");
    if (carry)
    {
        eather.write(instance, *carry);
        if (eather.read(instance) != carry) return refuse("The stock Eather carry did not survive restore");
    }
    current->autosave->SetPropertyValueInContainer(instance, false);
    current->travel_step->SetPropertyValueInContainer(instance, 0.0);
    if (!current->installed(load.save, slot) || current->travel_step->GetPropertyValueInContainer(instance) != 0.0)
        return refuse("host_save_resume_install_readback");
    return {scope::HostPreparation{instance, load.save, inventory->seed, inventory->backpack, inventory->equipment, carry}, {}};
}

scope::HostGenerationResult scope::prepare_host_resume(U::UWorld* world, std::string_view id, std::string_view generation)
{
    const auto prepared = prepare_host_resume_lease(world, nullptr, id, generation, HostResumeOwner::private_proof, std::nullopt);
    return {prepared.preparation ? prepared.preparation->save : nullptr, prepared.reason};
}

scope::HostPreparationResult scope::prepare_ordinary_host_resume(U::UWorld* world, U::UObject* controller,
    std::string_view id, std::string_view generation, std::optional<double> carry)
{
    return prepare_host_resume_lease(world, controller, id, generation, HostResumeOwner::ordinary_host, carry);
}

bool scope::host_resume_installed(U::UWorld* world, std::string_view id, const U::UObject* expected_save)
{
    if (!U::IsInGameThreadRaw() || !expected_save) return false;
    const auto fields = guest_fields(world, nullptr, true);
    if (!fields) return false;
    std::scoped_lock lock{lifecycle};
    if (!selected || selected->id != id || fields->current_save() != expected_save) return false;
    if (creator_save)
        return !fields->at_title && creator_save->host_adopted && creator_save->owns(selected, fields->instance, expected_save) &&
            fields->current_slot() == creator_save->slot;
    if (!host_resume || !host_resume->owns(selected, fields->instance, expected_save)) return false;
    return !fields->at_title || (!fields->current_autosave() && fields->current_slot() == host_resume->slot);
}

std::optional<scope::HostPreparation> scope::observe_ordinary_host_resume(U::UWorld* world, std::string_view id,
    const U::UObject* expected_save)
{
    if (!U::IsInGameThreadRaw() || !expected_save) return {};
    const auto binding = current_local_pawn(world, true);
    if (!binding || binding->fields.at_title || binding->fields.current_save() != expected_save ||
        binding->current_save() != expected_save) return {};
    auto* instance = binding->fields.instance;
    std::scoped_lock lock{lifecycle};
    if (!selected || selected->id != id || !host_resume || host_resume->owner != HostResumeOwner::ordinary_host ||
        !host_resume->owns(selected, instance, expected_save)) return {};
    const auto carry = host_resume->installed_carry;
    if (carry && stock_eather_field(instance).read(instance) != carry) return {};
    auto* save = host_resume->save.Get();
    const auto inventory = host_inventory_summary(save);
    if (!inventory) return {};
    return HostPreparation{instance, save, inventory->seed, inventory->backpack, inventory->equipment, carry};
}

static scope::HostCaptureResult capture_generation(U::UWorld* world, U::UObject* controller, U::AActor* expected_pawn,
    std::string_view id, std::string_view generation, std::string_view expected_map, CaptureOwner owner, bool typed_inventory,
    const U::UObject* expected_save = nullptr)
{
    if (!U::IsInGameThreadRaw() || !scope_id(id) || !generation_slot(generation) ||
        !silverfish::world_path::package(expected_map) || !controller || !expected_pawn)
        return {{}, "host_save_capture_values"};
    const auto binding = current_local_pawn(world, true);
    if (!binding || binding->controller != controller || binding->pawn != expected_pawn ||
        !world_matches_map(world, expected_map) || !capture_phase(expected_map, owner))
        return {{}, "host_save_capture_pawn"};
    auto* instance = binding->fields.instance;
    auto* stock = binding->fields.current_save();
    if (!live(stock) || stock->GetClassPrivate() != binding->fields.save_class || binding->current_save() != stock ||
        (expected_save && stock != expected_save))
        return {{}, "host_save_capture_owner"};
    const auto lease = capture_route(id, instance, stock, owner);
    if (!lease) return {{}, "host_save_capture_scope"};

    const auto directory = attribute_path(lease->directory.substr(0, lease->directory.size() - 1));
    const auto folder = GetFileAttributesW(directory.c_str());
    if (folder == INVALID_FILE_ATTRIBUTES || !(folder & FILE_ATTRIBUTE_DIRECTORY) || (folder & FILE_ATTRIBUTE_REPARSE_POINT))
        return {{}, "host_save_capture_directory"};
    const auto slot = RC::to_wstring(generation);
    const auto file = attribute_path(lease->directory + slot + L".sav");
    const auto scoped_slot = lease->prefix + slot;
    if (const auto problem = generation_path_problem(file); !problem.empty()) return {{}, problem};

    const auto summary = host_summary(stock);
    if (!summary) return {{}, "host_save_capture_summary"};
    const auto source_stashes = has_stashes(stock);
    if (!source_stashes) return {{}, "host_save_capture_inventory"};
    std::string_view reason;
    const auto calls = stock_capture_calls(reason);
    if (!calls) return {{}, reason};

    const U::FWeakObjectPtr world_ref{world}, controller_ref{controller}, pawn_ref{expected_pawn}, instance_ref{instance}, stock_ref{stock};
    const auto owns_save = [&] {
        if (world_ref.Get() != world || controller_ref.Get() != controller || pawn_ref.Get() != expected_pawn ||
            instance_ref.Get() != instance || stock_ref.Get() != stock) return false;
        const auto current = current_local_pawn(world, true);
        return current && current->controller == controller && current->pawn == expected_pawn &&
            current->fields.instance == instance && current->fields.current_save() == stock && current->current_save() == stock &&
            world_matches_map(world, expected_map) && capture_phase(expected_map, owner) &&
            capture_route(id, instance, stock, owner) == lease;
    };
    if (!owns_save()) return {{}, "host_save_capture_scope_changed"};

    // Check the exact Windows path the scoped stock slot will write.
    if (const auto problem = generation_path_problem(file); !problem.empty()) return {{}, problem};
    const ExplicitGenerationSlot capture_slot{scoped_slot};
    // Pass the qualified private slot to stock even if teardown runs during
    // ProcessEvent. The routing hook accepts this exact scoped argument.
    if (!calls->write(stock, scoped_slot)) return {{}, "host_save_capture_serialization", true};
    if (!regular_save_file(file) || !owns_save()) return {{}, "host_save_capture_private_file", true};

    auto* loaded = calls->load.read(scoped_slot);
    if (!live(loaded) || loaded == stock || loaded->GetClassPrivate() != binding->fields.save_class || !owns_save())
        return {{}, "host_save_capture_readback", true};
    if (host_summary(loaded) != summary || host_summary(stock) != summary)
        return {{}, "host_save_capture_summary_readback", true};
    const auto loaded_stashes = has_stashes(loaded);
    if (!loaded_stashes || ((typed_inventory || *source_stashes || *loaded_stashes) &&
        !silverfish::inventory_census::verify_stash_snapshot(stock, loaded)))
        return {{}, "host_save_capture_inventory_readback", true};
    return {scope::HostCapture{std::string{generation}, std::string{expected_map}, RC::to_string(expected_pawn->GetFullName()),
        summary->seed, summary->backpack, summary->equipment, stock_eather_field(instance).read(instance)}, {}, true};
}

scope::GuestGenerationResult scope::prepare_detached_guest_generation(U::UWorld* world, U::UObject* controller,
    U::AActor* host_pawn, U::UObject* stock, std::string_view id, std::string_view generation)
{
    const auto owner = detached_guest_host(world, controller, host_pawn, stock, id);
    if (!owner || (!generation.empty() && !generation_slot(generation)))
        return {nullptr, "host_guest_save_prepare_scope"};
    auto* type = owner->binding.fields.save_class;
    std::string_view reason;
    U::UObject* loaded{};
    if (generation.empty())
        loaded = create_guest_save(type, reason);
    else
    {
        const auto name = RC::to_wstring(generation);
        if (!regular_save_file(attribute_path(owner->route->directory + name + L".sav")))
            return {nullptr, "host_guest_save_prepare_file"};
        const auto call = stock_loader(reason);
        if (!call) return {nullptr, reason};
        const auto slot = owner->route->prefix + name;
        const ExplicitGenerationSlot permit{slot};
        loaded = call->read(slot);
    }
    const auto current = detached_guest_host(world, controller, host_pawn, stock, id);
    if (!current || current->route != owner->route || current->binding.fields.instance != owner->binding.fields.instance)
        return {nullptr, "host_guest_save_prepare_owner_changed"};
    if (loaded == stock || !detached_guest_object(loaded, type))
        return {nullptr, reason.empty() ? "host_guest_save_prepare_readback" : reason};
    return {loaded, {}};
}

bool scope::reference_detached_guest_save(U::UObject* instance, U::UObject* detached, bool keep)
{
    if (!U::IsInGameThreadRaw()) return false;
    if (!live(instance) || !live(detached)) return !keep;
    static U::FWeakObjectPtr instance_type;
    auto* expected_instance = loaded_class(instance_type, STR("/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C"));
    auto* slot = field<U::FObjectProperty>(instance, STR("SaveSlot_Ref"));
    if (instance->GetClassPrivate() != expected_instance || !slot || !detached_guest_object(detached, slot->GetPropertyClass().Get()) ||
        slot->GetObjectPropertyValue(slot->ContainerPtrToValuePtr<void>(instance)) == detached) return false;
    return reference_save(instance, detached, keep);
}

scope::DetachedGuestCaptureResult scope::capture_detached_guest_generation(U::UWorld* world, U::UObject* controller,
    U::AActor* host_pawn, U::UObject* stock, U::UObject* detached, std::string_view id, std::string_view generation)
{
    const auto owner = detached_guest_host(world, controller, host_pawn, stock, id);
    if (!owner || !generation_slot(generation) || detached == stock ||
        !detached_guest_object(detached, owner->binding.fields.save_class))
        return {{}, "host_guest_save_capture_scope"};
    auto* health = field<U::FDoubleProperty>(detached, STR("PlayerHealth"));
    auto* equipment = field<U::FArrayProperty>(detached, STR("PlayerEquipment"));
    auto* backpack = field<U::FArrayProperty>(detached, STR("PlayerBackpack"));
    const std::array<U::FProperty*, 5> fields{health, equipment,
        field<U::FStructProperty>(detached, STR("PlayerArmor")), field<U::FStructProperty>(detached, STR("PlayerHelmet")),
        field<U::FIntProperty>(detached, STR("PlayerEquipIndex"))};
    if (!backpack || std::ranges::find(fields, nullptr) != fields.end()) return {{}, "host_guest_save_capture_schema"};
    const auto xp = silverfish::stock_board_contract::read_quest_xp(detached);
    if (!xp) return {{}, "host_guest_save_capture_quest_xp_schema"};
    const auto hit_points = health->GetPropertyValueInContainer(detached);
    U::FScriptArrayHelper bag(backpack, backpack->ContainerPtrToValuePtr<void>(detached));
    U::FScriptArrayHelper slots(equipment, equipment->ContainerPtrToValuePtr<void>(detached));
    const DetachedGuestCapture summary{bag.Num(), slots.Num(), hit_points};
    if (!std::isfinite(hit_points) || summary.backpack < 0 || summary.backpack > 4096 ||
        summary.equipment < 0 || summary.equipment > 4096)
        return {{}, "host_guest_save_capture_values"};
    const auto directory = attribute_path(owner->route->directory.substr(0, owner->route->directory.size() - 1));
    const auto folder = GetFileAttributesW(directory.c_str());
    if (folder == INVALID_FILE_ATTRIBUTES || !(folder & FILE_ATTRIBUTE_DIRECTORY) || (folder & FILE_ATTRIBUTE_REPARSE_POINT))
        return {{}, "host_guest_save_capture_directory"};
    const auto name = RC::to_wstring(generation);
    const auto file = attribute_path(owner->route->directory + name + L".sav");
    if (const auto error = generation_path_problem(file); !error.empty()) return {{}, error};
    std::string_view reason;
    const auto calls = stock_capture_calls(reason);
    if (!calls) return {{}, reason};
    const U::FWeakObjectPtr source{detached};
    const auto owns = [&] {
        if (source.Get() != detached) return false;
        const auto current = detached_guest_host(world, controller, host_pawn, stock, id);
        return current && current->route == owner->route && current->binding.fields.instance == owner->binding.fields.instance;
    };
    if (!owns()) return {{}, "host_guest_save_capture_owner_changed"};

    const auto slot = owner->route->prefix + name;
    const ExplicitGenerationSlot permit{slot};
    if (!calls->write(detached, slot)) return {{}, "host_guest_save_capture_serialization", true};
    if (!regular_save_file(file) || !owns()) return {{}, "host_guest_save_capture_private_file", true};
    auto* loaded = calls->load.read(slot);
    if (loaded == stock || loaded == detached || !detached_guest_object(loaded, owner->binding.fields.save_class) || !owns())
        return {{}, "host_guest_save_capture_readback", true};
    if (health->GetPropertyValueInContainer(detached) != hit_points ||
        std::ranges::any_of(fields, [&](auto* property) { return !property->Identical_InContainer(detached, loaded); }) ||
        !inventory_census::verify_stash_snapshot(detached, loaded))
        return {{}, "host_guest_save_capture_inventory_readback", true};
    if (silverfish::stock_board_contract::read_quest_xp(detached) != xp ||
        silverfish::stock_board_contract::read_quest_xp(loaded) != xp)
        return {{}, "host_guest_save_capture_quest_xp_readback", true};
    return {summary, {}, true};
}

static int lua_capture_host_generation(const Lua& lua)
{
    auto* stack = lua.get_lua_state();
    if (!U::IsInGameThreadRaw() || lua_gettop(stack) != 6 || lua_type(stack, 4) != LUA_TSTRING ||
        lua_type(stack, 5) != LUA_TSTRING || !lua_isboolean(stack, 6)) return 0;
    const auto slot = stack_id(stack, 4, 6);
    const auto map = stack_id(stack, 5, 6);
    const auto typed_inventory = lua_toboolean(stack, 6) != 0;
    auto* world = wrapped<RC::LuaType::UWorld>(lua, 1, "UWorld");
    auto* controller = wrapped<RC::LuaType::AActor>(lua, 2, "AActor");
    auto* pawn = wrapped<RC::LuaType::AActor>(lua, 3, "AActor");
    const auto captured = capture_generation(world, controller, pawn, scope::selected_id(), slot, map,
        CaptureOwner::ordinary_host, typed_inventory);
    if (!captured.capture)
    {
        lua_pushnil(stack);
        lua_pushlstring(stack, captured.reason.data(), captured.reason.size());
        lua_pushboolean(stack, captured.wrote);
        return 3;
    }

    const auto& result = *captured.capture;
    lua_createtable(stack, 0, 7);
    const auto text_field = [stack](const char* name, const std::string& value) {
        lua_pushlstring(stack, value.data(), value.size());
        lua_setfield(stack, -2, name);
    };
    const auto integer_field = [stack](const char* name, std::int32_t value) {
        lua_pushinteger(stack, value);
        lua_setfield(stack, -2, name);
    };
    text_field("slot", result.slot);
    text_field("map", result.map);
    text_field("pawn", result.pawn);
    integer_field("seed", result.seed);
    integer_field("backpack_count", result.backpack_count);
    integer_field("equipment_count", result.equipment_count);
    if (result.eather_remainder)
    {
        lua_pushnumber(stack, *result.eather_remainder);
        lua_setfield(stack, -2, "eather_remainder");
    }
    return 1;
}

static int lua_prepare_host_generation(const Lua& lua)
{
    auto* stack = lua.get_lua_state();
    if (!U::IsInGameThreadRaw() || lua_gettop(stack) != 4 || lua_type(stack, 3) != LUA_TSTRING ||
        (!lua_isnil(stack, 4) && lua_type(stack, 4) != LUA_TNUMBER)) return 0;
    const auto slot = stack_id(stack, 3, 4);
    const auto carry = lua_isnil(stack, 4) ? std::nullopt : std::optional<double>{lua_tonumber(stack, 4)};
    auto* world = wrapped<RC::LuaType::UWorld>(lua, 1, "UWorld");
    auto* controller = wrapped<RC::LuaType::AActor>(lua, 2, "AActor");
    const auto prepared = scope::prepare_host_generation(world, controller, scope::selected_id(), slot, carry);
    if (!prepared.preparation)
    {
        lua_pushnil(stack);
        lua_pushlstring(stack, prepared.reason.data(), prepared.reason.size());
        return 2;
    }

    const auto& result = *prepared.preparation;
    lua_createtable(stack, 0, 7);
    lua_pushlstring(stack, slot.data(), slot.size());
    lua_setfield(stack, -2, "slot");
    const auto integer_field = [stack](const char* name, lua_Integer value) {
        lua_pushinteger(stack, value);
        lua_setfield(stack, -2, name);
    };
    integer_field("instance", static_cast<lua_Integer>(reinterpret_cast<std::uintptr_t>(result.instance)));
    integer_field("save", static_cast<lua_Integer>(reinterpret_cast<std::uintptr_t>(result.save)));
    integer_field("seed", result.seed);
    integer_field("backpack_count", result.backpack_count);
    integer_field("equipment_count", result.equipment_count);
    if (result.eather_remainder)
    {
        lua_pushnumber(stack, *result.eather_remainder);
        lua_setfield(stack, -2, "eather_remainder");
    }
    return 1;
}

scope::HostCaptureResult scope::capture_host_generation(U::UWorld* world, U::UObject* controller, U::AActor* expected_pawn,
    std::string_view id, std::string_view generation, std::string_view expected_map)
{
    return capture_generation(world, controller, expected_pawn, id, generation, expected_map, CaptureOwner::native_resume, true);
}

scope::HostCaptureResult scope::capture_ordinary_host_generation(U::UWorld* world, U::UObject* controller,
    U::AActor* expected_pawn, const U::UObject* expected_save, std::string_view id, std::string_view generation,
    std::string_view expected_map)
{
    if (!expected_save) return {{}, "host_save_capture_owner"};
    return capture_generation(world, controller, expected_pawn, id, generation, expected_map, CaptureOwner::resident_host, true,
        expected_save);
}

scope::TitleResult scope::rollback_host_resume_at_title(U::UWorld* world, std::string_view id)
{
    if (!U::IsInGameThreadRaw()) return {false, false, title_required};
    const auto fields = guest_fields(world);
    if (!fields || !fields->at_title) return {false, false, title_required};
    std::scoped_lock lock{lifecycle};
    if (!selected || selected->id != id || (host_resume && host_resume->route != selected))
        return {false, false, scope_mismatch};
    bool mutated{};
    if (!restore_host_locked(fields->instance, mutated)) return {false, mutated, "The co-op host save could not be restored"};
    return {true, mutated, "The co-op host save was restored"};
}

void scope::cleanup_retired_host_resume()
{
    if (!retired_host_resume.load(std::memory_order_acquire) || !U::IsInGameThreadRaw()) return;
    std::scoped_lock lock{lifecycle};
    // Retry an off-thread retirement on the next game tick. Any failure on
    // that thread gets another chance at selection, outside the tick path.
    retired_host_resume.store(false, std::memory_order_release);
    bool mutated{};
    if (!selected) restore_host_locked(nullptr, mutated);
}

void silverfish::native_save_scope::register_lua(Lua& lua)
{
    lua.register_function("SilverfishSelectNativeSaveScope", lua_select);
    lua.register_function("SilverfishReleaseNativeSaveScope", lua_release);
    lua.register_function("SilverfishSelectedNativeSaveScope", lua_selected);
    lua.register_function("SilverfishCaptureNativeHostGeneration", lua_capture_host_generation);
    lua.register_function("SilverfishPrepareNativeHostGeneration", lua_prepare_host_generation);
    lua.register_function("SilverfishPrepareNativeGuestSaveView", lua_prepare_guest);
    lua.register_function("SilverfishRebindNativeGuestSaveView", lua_rebind_guest);
    lua.register_function("SilverfishStageNativeGuestWorldStart", lua_stage_guest_world);
    lua.register_function("SilverfishBeginNativeResidentGuest", lua_begin_resident_guest);
    lua.register_function("SilverfishReturnNativeResidentGuest", lua_return_resident_guest<false>);
    lua.register_function("SilverfishFinishNativeResidentGuest", lua_return_resident_guest<true>);
    lua.register_function("SilverfishRestoreNativeGuestSaveView", lua_restore_guest);
}

bool silverfish::native_save_scope::active()
{
    return static_cast<bool>(current_route());
}

std::string scope::selected_id()
{
    const auto route = current_route();
    return route ? route->id : std::string{};
}

void silverfish::native_save_scope::clear()
{
    std::scoped_lock lock{lifecycle};
    selected.reset();
    retire_guest();
    retire_host_resume();
    bool restored{};
    restore_creator_view_locked(nullptr, restored);
    ++generation;
}

void silverfish::native_save_scope::uninstall_hooks()
{
    std::scoped_lock lock{lifecycle};
    selected.reset();
    retire_guest();
    retire_host_resume();
    bool restored{};
    restore_creator_view_locked(nullptr, restored);
    ++generation;
    remove_hooks();
}

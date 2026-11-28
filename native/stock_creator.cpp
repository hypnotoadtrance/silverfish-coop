#include "stock_creator.hpp"

#include "host_travel.hpp"
#include "listener_bind.hpp"
#include "zone_exit.hpp"

#include <chrono>
#include <cstddef>
#include <utility>

#include <Helpers/String.hpp>
#include <Unreal/AActor.hpp>
#include <Unreal/Core/Containers/FString.hpp>
#include <Unreal/CoreUObject/UObject/Class.hpp>
#include <Unreal/CoreUObject/UObject/FStrProperty.hpp>
#include <Unreal/CoreUObject/UObject/UnrealType.hpp>
#include <Unreal/FFrame.hpp>
#include <Unreal/FWeakObjectPtr.hpp>
#include <Unreal/UObjectHashTables.hpp>
#include <Unreal/UnrealInitializer.hpp>
#include <Unreal/World.hpp>

namespace
{
    namespace U = RC::Unreal;
    namespace creator = silverfish::native_stock_creator;
    namespace listener = silverfish::native_listener_bind;
    namespace save = silverfish::native_save_scope;
    namespace session = silverfish::session_observation;
    namespace title = silverfish::native_title_entry;
    namespace travel = silverfish::native_host_travel;
    using creator::Stage;
    using save::CreatorMode;
    using Clock = std::chrono::steady_clock;

    constexpr auto title_map = STR("/Game/Classes/Maps/MainMenu_P");
    constexpr std::string_view title_package = "/Game/Classes/Maps/MainMenu_P";
    constexpr std::string_view title_leaf = "MainMenu_P";
    constexpr auto editor_map = STR("/Game/Classes/Maps/CharacterSelect_Map_P");
    constexpr std::string_view editor_package = "/Game/Classes/Maps/CharacterSelect_Map_P";
    constexpr auto editor_world = STR("/Game/Classes/Maps/CharacterSelect_Map_P.CharacterSelect_Map_P");
    constexpr auto widget_class = STR("/Game/Classes/GUI/SubWidgets/NewGame_SubWidget.NewGame_SubWidget_C");
    constexpr auto editor_class = STR("/Game/Classes/GUI/Character_Editor_Widget.Character_Editor_Widget_C");
    constexpr auto controller_class = STR("/Game/Classes/Player/PlayerControler_FP.PlayerControler_FP_C");
    constexpr auto transition_timeout = std::chrono::seconds(30);

    struct Attempt
    {
        CreatorMode mode;
        Stage stage{Stage::opening}, return_result{Stage::cancelled};
        std::string scope, slot, guest_attempt, map;
        std::wstring destination;
        std::uint16_t port{};
        U::FWeakObjectPtr source, instance, working_save, editor, editor_panel, hosted_world, hosted_driver, return_source;
        bool load_seen{}, restored{}, explicit_return{};
        Clock::time_point deadline;
        creator::ResolveDestination resolve;
        creator::ObserveGuestEditor observe_editor;
        creator::CaptureGuest capture;
        std::optional<creator::GuestChoice> guest;
        std::string_view diagnostic;
    };

    struct LoadParameters
    {
        U::UObject* world_context;
        U::FName level;
        bool absolute;
        U::FString options;
    };

    std::optional<Attempt> active_creator;
    U::FWeakObjectPtr hooked_open;
    U::CallbackId open_hook{U::InvalidCallbackId};

    bool available()
    {
        return U::IsInGameThreadRaw() && U::UnrealInitializer::ShouldUseHashTables();
    }

    bool live(U::UObject* object)
    {
        constexpr auto excluded = static_cast<U::EObjectFlags>(U::RF_ClassDefaultObject | U::RF_ArchetypeObject |
            U::RF_BeginDestroyed | U::RF_FinishDestroyed);
        return object && !object->IsUnreachable() && !object->HasAnyFlags(excluded);
    }

    template <typename Type>
    Type* loaded(U::FWeakObjectPtr& cache, const U::TCHAR* path)
    {
        if (auto* value = cache.Get()) return static_cast<Type*>(value);
        auto* value = U::Cast<Type>(U::FUObjectHashTables::StaticFindObjectByPath(nullptr, path, false, true));
        cache = value;
        return value;
    }

    template <typename Type>
    Type* field(U::UObject* owner, const U::TCHAR* name)
    {
        auto* property = owner ? U::CastField<Type>(owner->GetPropertyByNameInChain(name)) : nullptr;
        return property && property->GetArrayDim() == 1 ? property : nullptr;
    }

    U::UObject* object(U::UObject* owner, const U::TCHAR* name)
    {
        auto* property = field<U::FObjectProperty>(owner, name);
        return property ? property->GetObjectPropertyValue(property->ContainerPtrToValuePtr<void>(owner)) : nullptr;
    }

    const U::FObjectProperty* element(U::FArrayProperty* array)
    {
        auto* property = array ? U::CastField<U::FObjectProperty>(array->GetInner()) : nullptr;
        return property && property->GetArrayDim() == 1 ? property : nullptr;
    }

    template <typename Type>
    Type* parameter(U::UFunction* function, const U::TCHAR* name, std::size_t offset, std::size_t size, bool output = false)
    {
        auto* result = field<Type>(function, name);
        if (!result || !result->HasAnyPropertyFlags(U::CPF_Parm) || result->GetOffset_Internal() != offset ||
            result->GetSize() != size || result->HasAnyPropertyFlags(U::CPF_ReturnParm) != output ||
            (!output && result->HasAnyPropertyFlags(U::CPF_OutParm))) return nullptr;
        return result;
    }

    bool native_static(U::UObject* receiver, U::UFunction* function, int count, std::size_t size)
    {
        return receiver && receiver->HasAnyFlags(U::RF_ClassDefaultObject) && function &&
            function->GetOuterPrivate() == receiver->GetClassPrivate() && function->GetFunc() &&
            function->HasAllFunctionFlags(U::FUNC_Native | U::FUNC_Static) && !function->HasAnyFunctionFlags(U::FUNC_Net) &&
            function->GetNumParms() == count && function->GetParmsSize() == size;
    }

    template <typename Char>
    std::basic_string_view<Char> leaf(std::basic_string_view<Char> text)
    {
        const auto separator = text.rfind('/');
        return separator == text.npos ? text : text.substr(separator + 1);
    }

    bool world_is_editor(U::UWorld* world)
    {
        return live(world) && world->GetPathName() == editor_world;
    }

    U::UObject* owned_controller(U::UWorld* world, U::UObject* instance)
    {
        if (!live(world) || !live(instance) || instance != object(world, STR("OwningGameInstance"))) return nullptr;
        auto* local_players = field<U::FArrayProperty>(instance, STR("LocalPlayers"));
        auto* entry = element(local_players);
        if (!entry) return nullptr;
        U::FScriptArrayHelper players(local_players, local_players->ContainerPtrToValuePtr<void>(instance));
        if (players.Num() != 1) return nullptr;
        auto* player = entry->GetObjectPropertyValue(players.GetRawPtr(0));
        auto* controller = U::Cast<U::AActor>(live(player) ? object(player, STR("PlayerController")) : nullptr);
        static U::FWeakObjectPtr controller_type, local_type;
        auto* actual_controller = loaded<U::UClass>(controller_type, controller_class);
        auto* actual_player = loaded<U::UClass>(local_type, STR("/Script/Engine.LocalPlayer"));
        auto* dead = field<U::FBoolProperty>(controller, STR("bActorIsBeingDestroyed"));
        auto* role = field<U::FByteProperty>(controller, STR("Role"));
        return live(controller) && actual_player && player->IsA(actual_player) && actual_controller &&
            controller->GetClassPrivate() == actual_controller && controller->GetWorld() == world &&
            object(controller, STR("Player")) == player && dead && !dead->GetPropertyValueInContainer(controller) &&
            role && role->GetPropertyValueInContainer(controller) == 3 ? controller : nullptr;
    }

    U::UObject* editor_controller(U::UWorld* world, U::UObject* instance)
    {
        return world_is_editor(world) ? owned_controller(world, instance) : nullptr;
    }

    bool is_editor_panel(U::UWorld* world, U::UObject* controller, U::UObject* panel)
    {
        static U::FWeakObjectPtr editor_type, function_cache;
        auto* actual_editor = loaded<U::UClass>(editor_type, editor_class);
        auto* lookup = loaded<U::UFunction>(function_cache, STR("/Script/UMG.Widget:GetOwningPlayer"));
        if (!controller || !live(panel) || !actual_editor || panel->GetClassPrivate() != actual_editor || panel->GetWorld() != world ||
            !lookup || !lookup->HasAnyFunctionFlags(U::FUNC_Native) || lookup->GetNumParms() != 1 ||
            lookup->GetParmsSize() != sizeof(U::UObject*)) return false;
        auto* output = parameter<U::FObjectProperty>(lookup, STR("ReturnValue"), 0, sizeof(U::UObject*), true);
        if (!output) return false;
        U::UObject* expected{};
        panel->ProcessEvent(lookup, &expected);
        return expected == controller;
    }

    U::UObject* editor_panel(U::UWorld* world, U::UObject* instance)
    {
        auto* controller = editor_controller(world, instance);
        auto* menu_stack = field<U::FArrayProperty>(controller, STR("MenuStack"));
        auto* entry = element(menu_stack);
        if (!entry) return nullptr;
        U::FScriptArrayHelper menus(menu_stack, menu_stack->ContainerPtrToValuePtr<void>(controller));
        if (menus.Num() < 1 || menus.Num() > 32) return nullptr;
        auto* panel = entry->GetObjectPropertyValue(menus.GetRawPtr(menus.Num() - 1));
        return is_editor_panel(world, controller, panel) ? panel : nullptr;
    }

    bool widget_bit(U::UObject* widget, U::FWeakObjectPtr& cache, const U::TCHAR* path)
    {
        auto* lookup = loaded<U::UFunction>(cache, path);
        if (!lookup || !lookup->HasAnyFunctionFlags(U::FUNC_Native) || lookup->GetNumParms() != 1 ||
            lookup->GetParmsSize() != 1) return false;
        auto* output = parameter<U::FBoolProperty>(lookup, STR("ReturnValue"), 0, 1, true);
        if (!output || !output->IsNativeBool() || output->GetByteOffset() != 0) return false;
        std::uint8_t value{};
        widget->ProcessEvent(lookup, &value);
        return output->GetPropertyValueInContainer(&value);
    }

    U::UObject* create_widget(U::UObject* menu, U::UObject* controller)
    {
        struct CreateParameters { U::UObject* context; U::UClass* type; U::UObject* owner; U::UObject* widget{}; };
        static U::FWeakObjectPtr factory, factory_function, widget_type, user_widget, object_type, controller_type;
        auto* receiver = loaded<U::UObject>(factory, STR("/Script/UMG.Default__WidgetBlueprintLibrary"));
        auto* function = loaded<U::UFunction>(factory_function, STR("/Script/UMG.WidgetBlueprintLibrary:Create"));
        auto* type = loaded<U::UClass>(widget_type, widget_class);
        auto* base = loaded<U::UClass>(user_widget, STR("/Script/UMG.UserWidget"));
        auto* base_object = loaded<U::UClass>(object_type, STR("/Script/CoreUObject.Object"));
        auto* base_controller = loaded<U::UClass>(controller_type, STR("/Script/Engine.PlayerController"));
        if (!native_static(receiver, function, 4, sizeof(CreateParameters)) || !type || !base ||
            !type->IsChildOf(base) || !base_object || !base_controller) return nullptr;
        auto* context = parameter<U::FObjectProperty>(function, STR("WorldContextObject"),
            offsetof(CreateParameters, context), sizeof(CreateParameters::context));
        auto* input = parameter<U::FClassProperty>(function, STR("WidgetType"),
            offsetof(CreateParameters, type), sizeof(CreateParameters::type));
        auto* owner = parameter<U::FObjectProperty>(function, STR("OwningPlayer"),
            offsetof(CreateParameters, owner), sizeof(CreateParameters::owner));
        auto* output = parameter<U::FObjectProperty>(function, STR("ReturnValue"),
            offsetof(CreateParameters, widget), sizeof(CreateParameters::widget), true);
        if (!context || context->GetPropertyClass().Get() != base_object || !input || input->GetMetaClass().Get() != base ||
            !owner || owner->GetPropertyClass().Get() != base_controller || !output || output->GetPropertyClass().Get() != base)
            return nullptr;
        CreateParameters arguments{menu, type, controller};
        receiver->ProcessEvent(function, &arguments);
        return live(arguments.widget) && arguments.widget->GetClassPrivate() == type ? arguments.widget : nullptr;
    }

    bool terminal(Stage stage)
    {
        return stage == Stage::captured || stage == Stage::cancelled || stage == Stage::failed;
    }

    void return_to_title(Attempt& attempt, U::UWorld* world, Stage result, std::string_view diagnostic = {})
    {
        listener::cancel_host(world, attempt.port);
        attempt.load_seen = false;
        attempt.deadline = Clock::now() + transition_timeout;
        attempt.stage = Stage::returning;
        attempt.return_result = result;
        attempt.diagnostic = diagnostic;
        if (attempt.mode != CreatorMode::guest || attempt.restored) return;
        const auto restored = save::restore_creator_save(world, attempt.scope);
        attempt.restored = restored.accepted;
        if (!restored.accepted)
        {
            attempt.return_result = Stage::failed;
            attempt.diagnostic = restored.message;
            attempt.guest.reset();
        }
    }

    void route_level(U::UWorld* world, U::FName& name, bool& absolute, U::FString& options)
    {
        auto& attempt = *active_creator;
        const auto target = RC::to_string(name.ToString());
        const std::string_view target_leaf = leaf(std::string_view{target});
        const bool final_submit = absolute && options.Len() == 0 && target_leaf != title_leaf &&
            save::creator_save_written(world, attempt.scope, target_leaf);
        // Keep every scoped editor departure private, including a bad or
        // repeated callback. Singleplayer never acquires an Attempt.
        if (attempt.stage == Stage::travelling)
        {
            name = U::FName{attempt.destination.c_str(), U::FNAME_Add};
            absolute = true;
            options = U::FString{STR("listen")};
            return;
        }
        name = U::FName{title_map, U::FNAME_Add};
        absolute = true;
        options = U::FString{};
        if (attempt.stage == Stage::returning) return;

        if (target_leaf == title_leaf)
        {
            return_to_title(attempt, world, Stage::cancelled);
            return;
        }
        if (!final_submit)
        {
            return_to_title(attempt, world, Stage::failed, "The stock creator did not commit the working save");
            return;
        }
        if (attempt.mode == CreatorMode::guest)
        {
            const auto owned = save::observe_creator_save(world, attempt.scope);
            auto* panel = attempt.editor_panel.Get();
            // Stock can hide its own widget as part of confirmation.
            if (owned && is_editor_panel(world, editor_controller(world, owned->instance), panel))
                attempt.guest = attempt.capture(panel, owned->save);
            return_to_title(attempt, world, attempt.guest ? Stage::captured : Stage::failed,
                attempt.guest ? std::string_view{} : "The guest character choices could not be read");
            return;
        }

        const auto destination = attempt.resolve(target);
        if (!destination || *destination == editor_package || leaf(std::string_view{*destination}) != target_leaf ||
            !silverfish::native_zone::cooked_campaign_world(*destination) || !listener::arm_host(world, *destination, attempt.port))
        {
            return_to_title(attempt, world, Stage::failed, "The stock campaign destination could not be hosted");
            return;
        }
        const auto phase = session::update_phase(session::PhaseAction::host, *destination, attempt.port);
        if (!phase || phase->role != session::Role::host || phase->listen_port != attempt.port || phase->leaving)
        {
            session::reset_phase();
            return_to_title(attempt, world, Stage::failed, "The stock campaign listening phase could not be started");
            return;
        }
        attempt.map = *destination;
        attempt.destination = RC::to_wstring(*destination);
        attempt.stage = Stage::travelling;
        attempt.load_seen = false;
        attempt.deadline = Clock::now() + transition_timeout;
        name = U::FName{attempt.destination.c_str(), U::FNAME_Add};
        options = U::FString{STR("listen")};
    }

    bool install_open_hook()
    {
        if (hooked_open.Get() && open_hook != U::InvalidCallbackId) return true;
        static U::FWeakObjectPtr receiver_cache, function_cache, base_cache;
        auto* receiver = loaded<U::UObject>(receiver_cache, STR("/Script/Engine.Default__GameplayStatics"));
        auto* function = loaded<U::UFunction>(function_cache, STR("/Script/Engine.GameplayStatics:OpenLevel"));
        auto* base = loaded<U::UClass>(base_cache, STR("/Script/CoreUObject.Object"));
        if (!native_static(receiver, function, 4, sizeof(LoadParameters)) || function->GetReturnProperty()) return false;
        auto* context = parameter<U::FObjectProperty>(function, STR("WorldContextObject"),
            offsetof(LoadParameters, world_context), sizeof(LoadParameters::world_context));
        auto* level = parameter<U::FNameProperty>(function, STR("LevelName"),
            offsetof(LoadParameters, level), sizeof(LoadParameters::level));
        auto* absolute = parameter<U::FBoolProperty>(function, STR("bAbsolute"),
            offsetof(LoadParameters, absolute), sizeof(LoadParameters::absolute));
        auto* options = parameter<U::FStrProperty>(function, STR("Options"),
            offsetof(LoadParameters, options), sizeof(LoadParameters::options));
        if (!base || !context || context->GetPropertyClass().Get() != base || !level ||
            !absolute || !absolute->IsNativeBool() || absolute->GetByteOffset() != 0 || !options) return false;
        open_hook = function->RegisterPreHook([context](U::UnrealScriptFunctionCallableContext& call, void*) {
            if (!active_creator || !available()) return;
            auto* parameters = call.TheStack.Locals();
            if (!parameters) return;
            auto* source = context->GetObjectPropertyValue(context->ContainerPtrToValuePtr<void>(parameters));
            auto* world = live(source) ? source->GetWorld() : nullptr;
            auto& attempt = *active_creator;
            if (!world_is_editor(world) || !attempt.instance.Get() ||
                object(world, STR("OwningGameInstance")) != attempt.instance.Get() ||
                (attempt.editor.Get() && attempt.editor.Get() != world) || save::selected_id() != attempt.scope ||
                terminal(attempt.stage) || attempt.stage == Stage::verified) return;
            if (attempt.stage == Stage::opening)
            {
                if (!attempt.load_seen) return;
                attempt.editor = world;
                attempt.stage = Stage::creating;
            }

            auto& args = *reinterpret_cast<LoadParameters*>(parameters);
            try { route_level(world, args.level, args.absolute, args.options); }
            catch (const std::exception&)
            {
                args.level = U::FName{title_map, U::FNAME_Add};
                args.absolute = true;
                args.options = U::FString{};
                return_to_title(attempt, world, Stage::failed, "The stock creator could not complete the submission");
            }
        });
        if (open_hook == U::InvalidCallbackId) return false;
        hooked_open = function;
        return true;
    }

    bool exact_title(U::UWorld* world, const std::optional<title::Input>& input)
    {
        if (!input || input->world != world) return false;
        const auto status = title::observe(*input);
        return status && status->ready();
    }

    save::TitleResult refused(std::string_view reason) { return {false, false, reason}; }

    save::TitleResult request_return(Attempt& attempt, U::UWorld* world, Stage result, std::string_view diagnostic = {})
    {
        auto* controller = owned_controller(world, attempt.instance.Get());
        if (!controller || !travel::request_local_title(world, controller))
            return refused("The stock creator could not return to title");
        // Editor OpenLevel may already have passed through our stock hook.
        if (attempt.stage != Stage::returning) return_to_title(attempt, world, result, diagnostic);
        else if (result == Stage::failed && attempt.return_result != Stage::failed)
        {
            attempt.return_result = result;
            attempt.diagnostic = diagnostic;
        }
        attempt.return_source = world;
        attempt.explicit_return = true;
        attempt.deadline = Clock::now() + transition_timeout;
        return {true, true, "returning from stock character creator"};
    }

    save::TitleResult begin(const title::Input& input, Attempt attempt)
    {
        if (!available() || active_creator || save::selected_id() != attempt.scope)
            return refused("The stock creator requires a selected co-op save at the title");
        const auto phase = session::observe_phase({title_package, true, false, false, false, true});
        if (!phase || phase->scope.role != session::Role::idle || phase->phase != session::Phase::ready)
            return refused("The stock creator requires an idle co-op session");
        const auto menu = title::observe(input);
        if (!menu || !menu->ready() || !install_open_hook()) return refused("The stock creator title is unavailable");
        auto* widget = create_widget(menu->menu, menu->controller);
        static U::FWeakObjectPtr lookup_cache;
        auto* call = loaded<U::UFunction>(lookup_cache,
            STR("/Game/Classes/GUI/SubWidgets/NewGame_SubWidget.NewGame_SubWidget_C:NewGame"));
        if (!widget || !call || call->GetOuterPrivate() != widget->GetClassPrivate() || !call->GetFunc() ||
            call->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net | U::FUNC_Static) ||
            call->GetNumParms() != 0 || call->GetParmsSize() != 0)
            return refused("The stock New Game widget is unavailable");

        const auto prepared = save::prepare_creator_save(input.world, menu->controller, attempt.scope, attempt.slot, attempt.mode);
        if (!prepared.accepted) return prepared;
        attempt.source = input.world;
        attempt.instance = object(input.world, STR("OwningGameInstance"));
        attempt.deadline = Clock::now() + transition_timeout;
        active_creator.emplace(std::move(attempt));
        widget->ProcessEvent(call, nullptr);
        const auto claimed = save::claim_creator_save(input.world, active_creator->scope);
        if (!claimed || claimed->instance != active_creator->instance.Get())
        {
            // New Game schedules its stock map change. Retain custody until
            // the exact title or editor can be recovered.
            active_creator->diagnostic = "New Game did not allocate the scoped creator save";
            return {false, true, active_creator->diagnostic};
        }
        active_creator->working_save = claimed->save;
        return {true, true, "opened stock character creator"};
    }
}

bool creator::active() { return active_creator.has_value(); }

save::TitleResult creator::begin_host(const title::Input& input, std::string_view scope,
    std::string_view slot, std::uint16_t port, ResolveDestination resolve)
{
    if (!port || !resolve) return refused("The stock host creator requires a private listener and destination resolver");
    Attempt attempt{CreatorMode::host};
    attempt.scope = scope;
    attempt.slot = slot;
    attempt.port = port;
    attempt.resolve = std::move(resolve);
    return begin(input, std::move(attempt));
}

save::TitleResult creator::begin_guest(const title::Input& input, std::string_view scope, std::string_view guest_attempt,
    ObserveGuestEditor observe_editor, CaptureGuest capture)
{
    if (guest_attempt.size() != 32 || !observe_editor || !capture)
        return refused("The stock guest creator requires a character projection and attempt ID");
    Attempt attempt{CreatorMode::guest};
    attempt.scope = scope;
    attempt.guest_attempt = guest_attempt;
    attempt.slot = "SFCoopGuestCreator_";
    attempt.slot.append(guest_attempt);
    attempt.observe_editor = std::move(observe_editor);
    attempt.capture = std::move(capture);
    return begin(input, std::move(attempt));
}

bool creator::accept_load(U::UWorld* source, std::wstring_view map, bool listen, bool remote)
{
    if (!available() || !active_creator || remote) return false;
    auto& attempt = *active_creator;
    if (save::selected_id() != attempt.scope) return false;
    const bool arriving_at_title = !listen && (map == title_map || map == leaf(std::wstring_view{title_map}));
    const bool leaving_editor = source && source == attempt.editor.Get();
    if (attempt.stage == Stage::opening && !attempt.load_seen && !listen && source == attempt.source.Get() &&
        (map == editor_map || map == leaf(std::wstring_view{editor_map})))
    {
        attempt.load_seen = true;
        return true;
    }
    if (attempt.stage == Stage::travelling && !attempt.load_seen && listen && leaving_editor && map == attempt.destination)
    {
        attempt.load_seen = true;
        return true;
    }
    if (!arriving_at_title)
    {
        if (leaving_editor && attempt.diagnostic.empty())
            attempt.diagnostic = attempt.stage == Stage::travelling ? "The prepared stock listen travel did not match" :
                "The stock editor attempted to leave before its submission was qualified";
        return false;
    }
    if (attempt.stage == Stage::creating && leaving_editor)
        return_to_title(attempt, source, Stage::cancelled);
    else if ((attempt.stage == Stage::travelling && attempt.load_seen && (!source || leaving_editor)) ||
        (attempt.stage == Stage::verified && source && source == attempt.hosted_world.Get()))
        return_to_title(attempt, source, Stage::failed, "The stock host returned to title");
    if (attempt.stage != Stage::returning || attempt.load_seen) return false;
    if (attempt.explicit_return)
    {
        if (!source || source != attempt.return_source.Get()) return false;
    }
    else if (!leaving_editor && source && source != attempt.hosted_world.Get()) return false;
    attempt.load_seen = true;
    return true;
}

std::optional<creator::Observation> creator::observe(U::UWorld* world, const std::optional<title::Input>& input)
{
    if (!available() || !active_creator || save::selected_id() != active_creator->scope) return {};
    auto& attempt = *active_creator;
    std::optional<session::Snapshot> connection;
    if (attempt.stage == Stage::opening && attempt.load_seen && world_is_editor(world) && attempt.instance.Get() &&
        object(world, STR("OwningGameInstance")) == attempt.instance.Get())
    {
        attempt.editor = world;
        attempt.stage = Stage::creating;
    }
    if (attempt.stage == Stage::creating && world == attempt.editor.Get())
    {
        if (!attempt.working_save.Get())
        {
            request_return(attempt, world, Stage::failed, attempt.diagnostic);
        }
        else if (attempt.mode == CreatorMode::guest && !attempt.editor_panel.Get())
        {
            auto* panel = editor_panel(world, attempt.instance.Get());
            if (panel)
            {
                if (attempt.observe_editor(panel))
                {
                    attempt.editor_panel = panel;
                    attempt.diagnostic = {};
                }
                else attempt.diagnostic = "The stock guest editor could not lock campaign controls";
            }
        }
    }
    if ((attempt.stage == Stage::travelling && attempt.load_seen) || attempt.stage == Stage::verified)
    {
        const auto owned = save::observe_creator_save(world, attempt.scope);
        if (owned && owned->save == attempt.working_save.Get())
        {
            connection = session::observe(world, session::Seat::host, attempt.map, true);
            if (connection && connection->driver && !connection->server_connection && !connection->pawns.empty() &&
                connection->pawns.front().guest_slot == 0 && connection->pawns.front().save == owned->save &&
                (attempt.stage != Stage::verified || (attempt.hosted_world.Get() == world &&
                    attempt.hosted_driver.Get() == connection->driver)))
            {
                attempt.hosted_world = world;
                attempt.hosted_driver = connection->driver;
                attempt.stage = Stage::verified;
            }
            else connection.reset();
        }
        if (world && session::world_package(world) == attempt.map)
        {
            if (connection) attempt.diagnostic = {};
            else attempt.diagnostic = owned ? "The stock host pawn has not adopted the working save" :
                "The stock host world has not adopted the working save";
        }
    }
    if (!terminal(attempt.stage) && attempt.stage != Stage::verified && attempt.stage != Stage::creating &&
        Clock::now() >= attempt.deadline && attempt.diagnostic.empty())
        attempt.diagnostic = "The stock creator did not complete its map change";
    const bool return_observed = attempt.stage == Stage::returning && (!attempt.explicit_return || attempt.load_seen);
    if (!terminal(attempt.stage) && exact_title(world, input) && (return_observed || attempt.stage == Stage::creating ||
        (attempt.stage != Stage::returning && Clock::now() >= attempt.deadline)))
    {
        if (!attempt.restored)
        {
            const auto restored = save::restore_creator_save(world, attempt.scope);
            attempt.restored = restored.accepted;
            if (!restored.accepted) attempt.diagnostic = restored.message;
        }
        const Stage result = attempt.stage == Stage::returning ? attempt.return_result :
            (attempt.stage == Stage::creating ? Stage::cancelled : Stage::failed);
        attempt.stage = attempt.restored ? result : Stage::failed;
        if (attempt.stage != Stage::captured) attempt.guest.reset();
        session::reset_phase();
    }
    return Observation{attempt.mode, attempt.stage, attempt.scope, attempt.slot, attempt.guest_attempt, attempt.map,
        attempt.diagnostic, attempt.port, attempt.guest ? &*attempt.guest : nullptr, std::move(connection)};
}

static U::UObject* qualified_editor(U::UWorld* world, std::string_view scope, CreatorMode mode)
{
    if (!available() || !active_creator || active_creator->mode != mode ||
        active_creator->stage != creator::Stage::creating || active_creator->scope != scope ||
        active_creator->editor.Get() != world) return nullptr;
    const auto owned = save::observe_creator_save(world, scope);
    if (!owned || owned->instance != active_creator->instance.Get() || owned->save != active_creator->working_save.Get())
        return nullptr;
    auto* panel = editor_panel(world, owned->instance);
    if (mode == CreatorMode::guest && active_creator->editor_panel.Get() != panel) return nullptr;
    static U::FWeakObjectPtr mounted_cache, visible_cache;
    return panel && widget_bit(panel, mounted_cache, STR("/Script/UMG.Widget:IsInViewport")) &&
        widget_bit(panel, visible_cache, STR("/Script/UMG.Widget:IsVisible")) ? panel : nullptr;
}

U::UObject* creator::qualified_host_editor(U::UWorld* world, std::string_view scope)
{
    return qualified_editor(world, scope, CreatorMode::host);
}

U::UObject* creator::qualified_guest_editor(U::UWorld* world, std::string_view scope)
{
    return qualified_editor(world, scope, CreatorMode::guest);
}

std::optional<save::CreatorView> creator::complete_host_adoption(const Observation& observed,
    const session::HostRoster& current)
{
    if (!available() || !active_creator || active_creator->mode != CreatorMode::host ||
        active_creator->stage != Stage::verified || !observed.connection || observed.connection->pawns.empty()) return {};
    const auto& attempt = *active_creator;
    const auto& connection = *observed.connection;
    if (observed.mode != attempt.mode || observed.stage != attempt.stage || observed.scope != attempt.scope ||
        observed.slot != attempt.slot || observed.map != attempt.map || observed.port != attempt.port ||
        connection.world != current.world || connection.driver != current.driver || connection.controller != current.controller ||
        current.world != attempt.hosted_world.Get() || current.driver != attempt.hosted_driver.Get() ||
        current.map != attempt.map || current.pawn != connection.pawns.front().actor ||
        connection.pawns.front().save != attempt.working_save.Get()) return {};
    const auto adopted = save::adopt_creator_host_save(current.world, current.controller, current.pawn, attempt.scope,
        attempt.slot, attempt.working_save.Get());
    if (!adopted) return {};
    active_creator.reset();
    return adopted;
}

save::TitleResult creator::cancel(U::UWorld* world, std::string_view scope)
{
    if (!available() || !active_creator || !world || active_creator->scope != scope || save::selected_id() != scope)
        return refused("The stock creator is not ready to cancel");
    auto& attempt = *active_creator;
    if (attempt.stage == Stage::returning)
    {
        if (attempt.explicit_return && !attempt.load_seen && attempt.return_source.Get() == world &&
            Clock::now() >= attempt.deadline)
            return request_return(attempt, world, attempt.return_result, attempt.diagnostic);
        return {true, false, "returning from stock character creator"};
    }
    if (terminal(attempt.stage))
    {
        auto* controller = owned_controller(world, attempt.instance.Get());
        const title::Input current{world, controller, title::Phase::ready};
        return exact_title(world, current) ? save::TitleResult{true, false, "The stock title is already available"}
            : refused("The stock creator has not returned to title");
    }
    if (attempt.stage == Stage::creating && attempt.editor.Get() == world)
        return request_return(attempt, world, Stage::cancelled);
    if (attempt.stage == Stage::opening && attempt.source.Get() == world)
    {
        // Stock schedules a delayed editor travel. Hold the scoped view until
        // reloading this exact title retires the departing world's latent work.
        return request_return(attempt, world, Stage::cancelled);
    }
    if (attempt.mode == CreatorMode::host && (attempt.stage == Stage::travelling || attempt.stage == Stage::verified) &&
        attempt.load_seen && session::world_package(world) == attempt.map)
    {
        const auto owned = save::observe_creator_save(world, scope);
        const auto* driver = object(world, STR("NetDriver"));
        const bool driver_matches = attempt.stage == Stage::travelling || (attempt.hosted_world.Get() == world &&
            attempt.hosted_driver.Get() == driver);
        if (owned && owned->instance == attempt.instance.Get() && owned->save == attempt.working_save.Get() &&
            driver && driver_matches)
            return request_return(attempt, world, Stage::cancelled);
    }
    return refused("The stock creator is not ready to cancel");
}

save::TitleResult creator::finish(const title::Input& input, std::string_view scope)
{
    if (!available() || !active_creator || active_creator->scope != scope || !terminal(active_creator->stage) ||
        !exact_title(input.world, input)) return refused("The stock creator has not returned to title");
    if (!active_creator->restored)
    {
        const auto restored = save::restore_creator_save(input.world, scope);
        if (!restored.accepted) return restored;
    }
    active_creator.reset();
    return {true, true, "cleared stock character creator"};
}

void creator::uninstall_hooks()
{
    auto* function = U::Cast<U::UFunction>(hooked_open.Get());
    if (function && open_hook != U::InvalidCallbackId) function->UnregisterHook(open_hook);
    open_hook = U::InvalidCallbackId;
    hooked_open = U::FWeakObjectPtr{};
    active_creator.reset();
}

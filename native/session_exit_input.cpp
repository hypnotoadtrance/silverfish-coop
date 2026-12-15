#include "session_exit_input.hpp"
#include "campaign_escape.hpp"
#include <Unreal/Property/FSoftObjectProperty.hpp>
#include <Unreal/SoftObjectPtr.hpp>
#include "interaction_input.hpp"
#include "title_surface.hpp"
#include "world_path.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include <LuaMadeSimple/LuaMadeSimple.hpp>
#include <LuaType/LuaUObject.hpp>
#include <Unreal/AActor.hpp>
#include <Unreal/CoreUObject/UObject/Class.hpp>
#include <Unreal/CoreUObject/UObject/UnrealType.hpp>
#include <Unreal/FFrame.hpp>
#include <Unreal/FWeakObjectPtr.hpp>
#include <Unreal/Hooks.hpp>
#include <Unreal/UnrealInitializer.hpp>
#include <Unreal/UObjectGlobals.hpp>
#include <Unreal/World.hpp>
#include <Windows.h>

namespace
{
    namespace U = RC::Unreal;
    namespace Hooks = U::Hook;
    namespace ExitInput = silverfish::native_session_exit_input;
    namespace surface = silverfish::native_title_surface;
    using Lua = RC::LuaMadeSimple::Lua;
    using Iteration = Hooks::TCallbackIterationData<void>;
    using Clock = std::chrono::steady_clock;
    using Address = std::uintptr_t;

    constexpr auto owner = STR("SilverfishCoopNative");
    constexpr auto pause_path = STR("/Game/Classes/GUI/Menu_Pause_Widget.Menu_Pause_Widget_C");
    constexpr auto confirm_path = STR("/Game/Classes/GUI/New/ConfirmationScreen.ConfirmationScreen_C");
    constexpr auto pawn_path = STR("/Game/Classes/Player/Player_FP.Player_FP_C");
    constexpr auto controller_path = STR("/Game/Classes/Player/PlayerControler_FP.PlayerControler_FP_C");
    constexpr auto instance_path = STR("/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C");
    constexpr auto quit_name = STR("QuitToMenu");
    constexpr auto save_name =
        STR("BndEvt__Menu_Pause_Widget_Button_SaveAndQuit_K2Node_ComponentBoundEvent_5_Pressed__DelegateSignature");
    constexpr auto lease_limit = std::chrono::seconds(5);
    constexpr auto pending_limit = std::chrono::seconds(3);
    constexpr auto repeat_limit = std::chrono::seconds(15);
    constexpr auto max_serial = (std::uint64_t{1} << 53) - 1;

    enum class Role : unsigned { host = 1, client = 2 };
    enum class Intent : int { quit_to_menu = 1, save_and_quit = 2 };
    enum class SteamInvite : unsigned { hidden, ready, opening, retry, friends, overlay };

    struct Lease
    {
        std::string token;
        Role role;
        Address world, controller, pawn;
        std::uint64_t native_scene{};

        bool operator==(const Lease&) const = default;
    };

    template <typename String>
    bool exact_token(String token)
    {
        using Char = typename String::value_type;
        if (token.size() != 32) return false;
        bool nonzero = false;
        for (const Char unit : token)
        {
            if (!((unit >= '0' && unit <= '9') || (unit >= 'a' && unit <= 'f'))) return false;
            nonzero |= unit != '0';
        }
        return nonzero;
    }

    bool enabled(const wchar_t* name)
    {
        wchar_t value[2]{};
        return GetEnvironmentVariableW(name, value, 2) == 1 && value[0] == L'1';
    }

    struct Offer
    {
        std::string token;
        Role role{};
        Clock::time_point expires{};
        std::uint64_t press{};
        Intent intent{};
        bool taken{};
    };

    std::mutex offer_mutex;
    Offer offer;
    std::string retired_offer_token;
    struct SteamOffer
    {
        std::string token;
        SteamInvite state{};
        bool pressed{};
        Clock::time_point next_press{};
    };
    SteamOffer steam_offer;
    std::atomic<bool> installed{};
    // The scene binds on the game thread. A role token cannot move to a different world or pawn.
    std::optional<Lease> binding;
    bool bound{};

    bool active_offer()
    {
        return !offer.token.empty() && Clock::now() < offer.expires;
    }

    // Caller holds offer_mutex. Keep the old token invalid across worker renewals.
    void retire_bound_offer()
    {
        retired_offer_token = std::move(offer.token);
        offer = {};
        steam_offer = {};
    }

    // Caller holds offer_mutex. The existing host Pause lease owns this action.
    bool active_steam_offer(std::string_view token)
    {
        return active_offer() && offer.role == Role::host && offer.token == token && !offer.press;
    }

    std::optional<ExitInput::PauseOffer> bind_offer(Lease lease)
    {
        bound = false;
        std::lock_guard lock(offer_mutex);
        if (!active_offer() || offer.role != lease.role) return {};
        lease.token = offer.token;
        if (binding && binding->token == lease.token && *binding != lease)
        {
            retire_bound_offer();
            return {};
        }
        if (!binding || *binding != lease) binding = std::move(lease);
        bound = true;
        return ExitInput::PauseOffer{offer.token, offer.press};
    }

    int bind_scene(const Lua& lua)
    {
        if (!installed.load(std::memory_order_acquire) || !U::IsInGameThreadRaw()) return 0;
        bound = false;
        if (lua.get_stack_size() != 4 || !lua.is_integer(1) || !lua.is_integer(2) ||
            !lua.is_integer(3) || !lua.is_integer(4)) return 0;
        const auto role = static_cast<Role>(lua.get_integer());
        const auto world = lua.get_integer();
        const auto controller = lua.get_integer();
        const auto pawn = lua.get_integer();
        if (world <= 0 || controller <= 0 || pawn <= 0) return 0;

        const auto state = bind_offer({{}, role, static_cast<Address>(world), static_cast<Address>(controller),
            static_cast<Address>(pawn)});
        if (!state) return 0;
        lua.set_string(state->token);
        lua.set_integer(static_cast<std::int64_t>(state->press));
        return 2;
    }

    std::optional<Lease> read_lease()
    {
        if (!bound || !binding) return {};
        std::lock_guard lock(offer_mutex);
        return active_offer() && offer.token == binding->token && offer.role == binding->role ? binding : std::nullopt;
    }

    bool publish(const Lease& lease, std::uint64_t serial, Intent intent)
    {
        std::lock_guard lock(offer_mutex);
        if (!active_offer() || offer.token != lease.token || offer.role != lease.role || offer.press) return false;
        offer.press = serial;
        offer.intent = intent;
        return true;
    }

    template <typename T>
    T* find(const U::TCHAR* path)
    {
        return U::UObjectGlobals::StaticFindObject<T*>(nullptr, nullptr, path);
    }

    bool live(U::UObject* object)
    {
        constexpr auto excluded = static_cast<U::EObjectFlags>(U::RF_ClassDefaultObject | U::RF_ArchetypeObject |
            U::RF_BeginDestroyed | U::RF_FinishDestroyed);
        return object && !object->HasAnyFlags(excluded) && !object->IsUnreachable();
    }

    bool exact(U::UObject* object, const U::TCHAR* path)
    {
        return live(object) && object->GetClassPrivate() == find<U::UClass>(path);
    }

    template <typename T>
    T* field(U::UObject* object, const U::TCHAR* name)
    {
        auto* property = object ? U::CastField<T>(object->GetPropertyByNameInChain(name)) : nullptr;
        return property && property->GetArrayDim() == 1 ? property : nullptr;
    }

    U::UObject* object_field(U::UObject* object, const U::TCHAR* name)
    {
        auto* property = field<U::FObjectProperty>(object, name);
        return property ? property->GetObjectPropertyValue(property->ContainerPtrToValuePtr<void>(object)) : nullptr;
    }

    bool bool_field(U::UObject* object, const U::TCHAR* name, bool expected)
    {
        auto* property = field<U::FBoolProperty>(object, name);
        return property && property->GetPropertyValueInContainer(object) == expected;
    }

    Address address(U::UObject* object) { return reinterpret_cast<Address>(object); }

    struct ObjectArray
    {
        U::FObjectProperty* entry{};
        std::optional<U::FScriptArrayHelper> values;

        ObjectArray(U::UObject* receiver, const U::TCHAR* name)
        {
            if (auto* property = field<U::FArrayProperty>(receiver, name))
            {
                entry = U::CastField<U::FObjectProperty>(property->GetInner());
                if (entry) values.emplace(property, property->ContainerPtrToValuePtr<void>(receiver));
            }
        }

        int size() const { return values ? values->Num() : -1; }

        U::UObject* at(int index)
        {
            return index >= 0 && index < size() ? entry->GetObjectPropertyValue(values->GetRawPtr(index)) : nullptr;
        }

        int count(U::UObject* object)
        {
            int matches{};
            for (int index = 0; index < size(); ++index)
                if (at(index) == object) ++matches;
            return matches;
        }
    };

    bool stock_actor(U::UObject* actor, U::UObject* world, int expected_role)
    {
        if (!live(actor) || static_cast<U::AActor*>(actor)->GetWorld() != world ||
            !bool_field(actor, STR("bActorIsBeingDestroyed"), false)) return false;
        auto* role = field<U::FByteProperty>(actor, STR("Role"));
        return role && role->GetPropertyValueInContainer(actor) == expected_role;
    }

    struct Seat
    {
        U::FWeakObjectPtr world{}, instance{}, controller{}, pawn{}, driver{}, local{}, viewport{}, connection{};

        bool current(const Lease& lease) const
        {
            auto* w = world.Get();
            auto* game = instance.Get();
            auto* c = controller.Get();
            auto* p = pawn.Get();
            auto* d = driver.Get();
            auto* l = local.Get();
            auto* v = viewport.Get();
            auto* net = connection.Get();
            const int expected_role = lease.role == Role::host ? 3 : 2;
            if (!live(w) || !live(game) || !live(d) || !live(l) || !live(v) ||
                address(w) != lease.world || address(c) != lease.controller || address(p) != lease.pawn ||
                !stock_actor(p, w, expected_role) ||
                ((lease.role == Role::host || lease.native_scene) && !stock_actor(c, w, expected_role)) ||
                !live(c) || static_cast<U::AActor*>(c)->GetWorld() != w ||
                !bool_field(c, STR("bActorIsBeingDestroyed"), false) || !bool_field(c, STR("Loading"), false) ||
                object_field(w, STR("OwningGameInstance")) != game ||
                object_field(w, STR("NetDriver")) != d || object_field(d, STR("World")) != w ||
                object_field(c, STR("Player")) != l || object_field(l, STR("PlayerController")) != c ||
                object_field(l, STR("ViewportClient")) != v || object_field(v, STR("World")) != w ||
                object_field(v, STR("GameInstance")) != game ||
                object_field(c, STR("Pawn")) != p || object_field(p, STR("Controller")) != c ||
                !field<U::FObjectProperty>(d, STR("ServerConnection")) || object_field(d, STR("ServerConnection")) != net)
                return false;
            if (lease.role == Role::host ? net != nullptr : (!live(net) || object_field(net, STR("Driver")) != d))
                return false;
            ObjectArray players(game, STR("LocalPlayers"));
            return players.size() == 1 && players.at(0) == l;
        }

        bool bind(U::UObject* w, const Lease& lease)
        {
            if (!live(w) || address(w) != lease.world ||
                !silverfish::world_path::object(std::wstring_view{w->GetPathName()})) return false;
            auto* game = object_field(w, STR("OwningGameInstance"));
            if (!exact(game, instance_path)) return false;
            ObjectArray players(game, STR("LocalPlayers"));
            if (players.size() != 1) return false;
            auto* l = players.at(0);
            auto* c = object_field(l, STR("PlayerController"));
            auto* p = object_field(c, STR("Pawn"));
            auto* d = object_field(w, STR("NetDriver"));
            auto* v = object_field(l, STR("ViewportClient"));
            auto* net = object_field(d, STR("ServerConnection"));
            if (!exact(l, STR("/Script/Engine.LocalPlayer")) || !exact(c, controller_path) ||
                !exact(p, pawn_path) || !live(d) || !exact(v, STR("/Script/Engine.GameViewportClient"))) return false;
            const auto* net_type = find<U::UClass>(STR("/Script/Engine.NetConnection"));
            if (lease.role == Role::client && (!live(net) || !net_type || !net->IsA(net_type))) return false;
            world = w;
            instance = game;
            controller = c;
            pawn = p;
            driver = d;
            local = l;
            viewport = v;
            connection = net;
            return current(lease);
        }
    };

    struct NativeScene
    {
        Lease identity;
        Seat seat;
    };
    std::optional<NativeScene> native_scene;
    std::uint64_t native_scene_serial{};
    U::FWeakObjectPtr set_game_paused{};
    U::CallbackId keep_running_hook{U::InvalidCallbackId};

    int read_pause_driver(const Lua& lua)
    {
        auto* stack = lua.get_lua_state();
        if (!U::IsInGameThreadRaw() || lua_gettop(stack) != 5 || !lua_isinteger(stack, 1) ||
            !lua_isinteger(stack, 2) || !lua_isinteger(stack, 3) || lua_type(stack, 4) != LUA_TSTRING ||
            !lua_isboolean(stack, 5)) return 0;
        const auto world_address = lua_tointeger(stack, 1);
        const auto controller_address = lua_tointeger(stack, 2);
        const auto pawn_address = lua_tointeger(stack, 3);
        if (world_address <= 0 || controller_address <= 0 || pawn_address <= 0) return 0;
        std::size_t size{};
        const auto* text = lua_tolstring(stack, 4, &size);
        const std::string_view map{text, size};
        if (!silverfish::world_path::package(map)) return 0;

        // The current interaction seat has checked the stock classes, reciprocal possession,
        // sole local player, transport and both live actor roles on this thread.
        auto* world = silverfish::native_interaction_input::current_listen_world();
        if (address(world) != static_cast<Address>(world_address)) return 0;
        constexpr std::wstring_view prefix = STR("World ");
        const auto name = world->GetFullName();
        const std::wstring_view full_name{name};
        if (!full_name.starts_with(prefix)) return 0;
        const auto path = full_name.substr(prefix.size());
        if (!silverfish::world_path::object(path) || path.substr(0, path.find('.')) != RC::to_wstring(map)) return 0;

        ObjectArray players(object_field(world, STR("OwningGameInstance")), STR("LocalPlayers"));
        auto* controller = players.size() == 1 ? object_field(players.at(0), STR("PlayerController")) : nullptr;
        auto* pawn = object_field(controller, STR("Pawn"));
        auto* driver = object_field(world, STR("NetDriver"));
        auto* connection = object_field(driver, STR("ServerConnection"));
        const bool guest = lua_toboolean(stack, 5);
        if (address(controller) != static_cast<Address>(controller_address) ||
            address(pawn) != static_cast<Address>(pawn_address) ||
            !bool_field(controller, STR("Loading"), false) || !live(driver) ||
            (guest ? !live(connection) : connection != nullptr)) return 0;

        RC::LuaType::auto_construct_object(lua, driver);
        return 1;
    }

    U::UFunction* script(const U::TCHAR* class_path, const U::TCHAR* name)
    {
        const auto path = RC::StringType{class_path} + STR(":") + name;
        auto* function = find<U::UFunction>(path.c_str());
        return function && function->GetOuterPrivate() == find<U::UClass>(class_path) &&
            !function->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) ? function : nullptr;
    }

    U::FBoolProperty* bool_result(U::UFunction* function, int offset)
    {
        auto* result = function ? U::CastField<U::FBoolProperty>(function->GetReturnProperty()) : nullptr;
        return result && result->GetArrayDim() == 1 && result->GetOffset_Internal() == offset ? result : nullptr;
    }

    std::optional<bool> widget_status(U::UObject* widget, const U::TCHAR* path)
    {
        auto* function = find<U::UFunction>(path);
        auto* result = bool_result(function, 0);
        if (!result || function->GetNumParms() != 1 || function->GetParmsSize() != 1 ||
            !function->HasAnyFunctionFlags(U::FUNC_Native)) return {};
        std::uint8_t parameters{};
        widget->ProcessEvent(function, &parameters);
        return result->GetPropertyValueInContainer(&parameters);
    }

    bool mounted(U::UObject* widget)
    {
        return widget_status(widget, STR("/Script/UMG.Widget:IsInViewport")) == true &&
            widget_status(widget, STR("/Script/UMG.Widget:IsVisible")) == true;
    }

    std::optional<U::UObject*> widget_player(U::UObject* widget)
    {
        auto* function = find<U::UFunction>(STR("/Script/UMG.Widget:GetOwningPlayer"));
        auto* result = function ? U::CastField<U::FObjectProperty>(function->GetReturnProperty()) : nullptr;
        if (!result || result->GetOffset_Internal() != 0 || function->GetNumParms() != 1 ||
            function->GetParmsSize() != sizeof(U::UObject*) || !function->HasAnyFunctionFlags(U::FUNC_Native))
            return {};
        U::UObject* controller{};
        widget->ProcessEvent(function, &controller);
        return controller;
    }

    bool pause_belongs(U::UObject* widget, const Seat& seat)
    {
        return live(widget) && widget->GetWorld() == seat.world.Get() &&
            widget->GetOuterPrivate() == seat.instance.Get() && widget_player(widget) == seat.controller.Get();
    }

    U::UObject* top_pause(const NativeScene& scene)
    {
        if (!scene.seat.current(scene.identity)) return nullptr;
        ObjectArray stack(scene.seat.controller.Get(), STR("MenuStack"));
        auto* menu = stack.size() == 1 ? stack.at(0) : nullptr;
        return exact(menu, pause_path) && pause_belongs(menu, scene.seat) && mounted(menu) &&
            object_field(menu, STR("As Game Instance FP")) == scene.seat.instance.Get() ? menu : nullptr;
    }

    using Preferences = ExitInput::PartyHudPreferences;
    Preferences preferences;

    struct PartyToggle
    {
        bool Preferences::* value;
        std::string_view on, off;
    };
    constexpr std::array party_toggles{
        PartyToggle{&Preferences::enabled, "Party HUD: On", "Party HUD: Off"},
        PartyToggle{&Preferences::roster, "Party List: On", "Party List: Off"},
        PartyToggle{&Preferences::portraits, "Portraits: On", "Portraits: Off"},
        PartyToggle{&Preferences::names, "Player Names: On", "Player Names: Off"},
        PartyToggle{&Preferences::health, "Health Bars: On", "Health Bars: Off"},
        PartyToggle{&Preferences::markers, "World Markers: On", "World Markers: Off"},
    };
    constexpr std::array<std::string_view, 3> party_sizes{
        "HUD Size: Compact", "HUD Size: Normal", "HUD Size: Large"};
    constexpr auto party_size_action = party_toggles.size();
    constexpr auto party_back_action = party_size_action + 1;
    constexpr auto party_open_action = party_back_action + 1;

    struct PartyOptions
    {
        U::FWeakObjectPtr menu, anchor, button, panel;
        std::array<U::FWeakObjectPtr, party_back_action + 1> controls;
        std::deque<std::size_t> pending;
    };
    PartyOptions party_options;

    void close_party_options(U::UObject* controller = nullptr)
    {
        surface::remove_stock_notice(party_options.panel.Get());
        party_options.panel.Reset();
        party_options.controls = {};
        if (controller) surface::focus_stock_button(controller, party_options.button.Get());
    }

    void clear_party_options()
    {
        close_party_options();
        surface::remove_stock_button(party_options.button.Get(), party_options.anchor.Get());
        party_options = {};
    }

    std::string_view party_option_label(std::size_t action)
    {
        if (action == party_back_action) return "Back";
        const auto& current = ExitInput::party_hud_preferences();
        if (action == party_size_action) return party_sizes[static_cast<std::size_t>(current.size)];
        const auto& toggle = party_toggles[action];
        return current.*(toggle.value) ? toggle.on : toggle.off;
    }

    void sync_party_options(const NativeScene& scene)
    {
        auto* menu = top_pause(scene);
        auto* anchor = object_field(menu, STR("Button_SaveAndQuit"));
        if (!menu || !live(anchor))
        {
            clear_party_options();
            return;
        }
        auto* controller = scene.seat.controller.Get();
        if (party_options.menu.Get() != menu || party_options.anchor.Get() != anchor)
        {
            clear_party_options();
            party_options.menu = menu;
            party_options.anchor = anchor;
        }
        if (!party_options.button.Get())
            party_options.button = surface::append_stock_button(controller, anchor, "MULTIPLAYER OPTIONS", 16.f);
        auto& queue = party_options.pending;
        if (queue.empty()) return;
        const auto action = queue.front();
        queue.pop_front();
        if (action == party_open_action)
        {
            if (party_options.panel.Get()) return;
            std::array<std::string_view, party_back_action + 1> labels;
            std::array<U::UObject*, party_back_action + 1> buttons{};
            for (std::size_t i = 0; i < labels.size(); ++i) labels[i] = party_option_label(i);
            party_options.panel = surface::show_stock_actions(controller, "Multiplayer Options", labels, buttons,
                surface::ActionPlacement::right, party_options.button.Get());
            if (!party_options.panel.Get()) return;
            for (std::size_t i = 0; i < buttons.size(); ++i) party_options.controls[i] = buttons[i];
            surface::focus_stock_button(controller, buttons.front());
            return;
        }
        if (!party_options.panel.Get()) return;
        if (action == party_back_action)
        {
            close_party_options(controller);
            return;
        }
        if (action == party_size_action)
            preferences.size = static_cast<Preferences::Size>((static_cast<std::size_t>(preferences.size) + 1) % party_sizes.size());
        else
        {
            const auto option = party_toggles[action].value;
            preferences.*option = !(preferences.*option);
        }
        if (!surface::set_stock_button_label(party_options.controls[action].Get(), party_option_label(action)))
            close_party_options(controller);
    }

    void observe_party_options_press(U::UObject* widget, U::UFunction* function)
    {
        if (party_options.pending.size() >= party_back_action + 1 || !native_scene || !party_options.menu.Get() ||
            top_pause(*native_scene) != party_options.menu.Get()) return;
        auto* controller = native_scene->seat.controller.Get();
        if (widget == party_options.button.Get() &&
            surface::is_stock_button_press(widget, function, controller, party_options.anchor.Get()))
        {
            party_options.pending.push_back(party_open_action);
            return;
        }
        auto* panel = party_options.panel.Get();
        for (std::size_t i = 0; panel && i < party_options.controls.size(); ++i)
            if (widget == party_options.controls[i].Get() &&
                surface::is_stock_action_press(panel, controller, widget, function))
                party_options.pending.push_back(i);
    }

    struct SteamButton
    {
        U::FWeakObjectPtr menu, anchor, widget;
        std::string token;
        SteamInvite state{};
    };
    SteamButton steam_button;

    void clear_steam_button()
    {
        if (steam_button.token.empty()) return;
        surface::remove_stock_button(steam_button.widget.Get(), steam_button.anchor.Get());
        steam_button = {};
    }

    void sync_steam_button(const NativeScene& scene, const std::optional<ExitInput::PauseOffer>& pause)
    {
        SteamInvite state{};
        if (pause && !pause->press)
        {
            std::lock_guard lock(offer_mutex);
            if (steam_offer.token == pause->token && active_steam_offer(pause->token))
                state = steam_offer.state;
        }
        auto* menu = state == SteamInvite::hidden ? nullptr : top_pause(scene);
        auto* anchor = object_field(menu, STR("Button_SaveAndQuit"));
        if (!menu || !live(anchor)) { clear_steam_button(); return; }
        if (steam_button.menu.Get() != menu || steam_button.anchor.Get() != anchor ||
            steam_button.token != pause->token)
        {
            clear_steam_button();
            steam_button.menu = menu;
            steam_button.anchor = anchor;
            steam_button.token = pause->token;
        }
        if (steam_button.state == state) return;

        constexpr std::array<std::string_view, 6> labels{
            "", "Invite Steam Friends", "Opening Steam...", "Retry Steam Lobby",
            "Steam Friends Can Join", "Steam Invites Unavailable"};
        const auto label = labels[static_cast<std::size_t>(state)];
        steam_button.state = state;
        auto* widget = steam_button.widget.Get();
        if (!widget)
        {
            widget = surface::append_stock_button(scene.seat.controller.Get(), anchor, label, 16.f);
            steam_button.widget = widget;
        }
        if (widget && !surface::update_stock_button(widget, label, state != SteamInvite::opening))
        {
            surface::remove_stock_button(widget, anchor);
            steam_button.widget.Reset();
        }
    }

    void observe_steam_press(U::UObject* widget, U::UFunction* function)
    {
        auto* menu = steam_button.menu.Get();
        if (!menu || !native_scene || native_scene->identity.role != Role::host || menu != top_pause(*native_scene) ||
            !surface::is_stock_button_press(widget, function, native_scene->seat.controller.Get(), steam_button.anchor.Get()))
            return;
        std::lock_guard lock(offer_mutex);
        const auto now = Clock::now();
        if (!active_steam_offer(steam_button.token) || steam_offer.token != steam_button.token ||
            steam_offer.state == SteamInvite::hidden || steam_offer.state == SteamInvite::opening ||
            now < steam_offer.next_press) return;
        steam_offer.pressed = true;
        steam_offer.next_press = now + std::chrono::milliseconds(225);
    }

    bool confirmation_context(U::UObject* dialog, const Seat& seat)
    {
        if (dialog->GetWorld() != seat.world.Get()) return false;
        const auto player = widget_player(dialog);
        if (!player) return false;
        if (*player) return *player == seat.controller.Get();
        // The stock graph supplies no explicit owner. Without a resolved player, require a local outer.
        auto* outer = dialog->GetOuterPrivate();
        return outer == seat.instance.Get() || outer == seat.world.Get();
    }

    bool confirm_binds(U::UObject* dialog, U::UObject* pause)
    {
        auto* property = field<U::FMulticastInlineDelegateProperty>(dialog, STR("Confirmed"));
        auto* signature = script(confirm_path, STR("Confirmed__DelegateSignature"));
        if (!signature || signature->GetNumParms() != 0 || !property ||
            property->GetSignatureFunction().Get() != signature || property->GetSize() != sizeof(U::FMulticastScriptDelegate))
            return false;
        const auto* delegate = property->ContainerPtrToValuePtr<U::FMulticastScriptDelegate>(dialog);
        const U::FName target{quit_name, U::FNAME_Find};
        return !target.IsNone() && delegate->Num() == 1 && delegate->Contains(pause, target);
    }

    bool stock_close(U::UObject* controller)
    {
        auto* function = script(controller_path, STR("CloseMenu"));
        auto* success = field<U::FBoolProperty>(function, STR("Success"));
        if (!success || success->GetOffset_Internal() != 0 ||
            !success->HasAllPropertyFlags(U::CPF_Parm | U::CPF_OutParm) || function->GetReturnProperty() ||
            function->GetNumParms() != 1 || function->GetParmsSize() != 1) return false;
        std::uint8_t parameters{};
        controller->ProcessEvent(function, &parameters);
        return success->GetPropertyValueInContainer(&parameters);
    }

    bool host_unpaused(U::UObject* world)
    {
        auto* statics = find<U::UObject>(STR("/Script/Engine.Default__GameplayStatics"));
        auto* function = find<U::UFunction>(STR("/Script/Engine.GameplayStatics:IsGamePaused"));
        auto* context = field<U::FObjectProperty>(function, STR("WorldContextObject"));
        auto* result = bool_result(function, sizeof(U::UObject*));
        struct Parameters { U::UObject* world; std::uint8_t paused; } parameters{world, 0};
        if (!statics || !context || context->GetOffset_Internal() != 0 || !result ||
            function->GetNumParms() != 2 || function->GetParmsSize() < sizeof(U::UObject*) + 1 ||
            function->GetParmsSize() > sizeof(parameters) || !function->HasAnyFunctionFlags(U::FUNC_Native))
            return false;
        statics->ProcessEvent(function, &parameters);
        return !result->GetPropertyValueInContainer(&parameters);
    }

    void install_keep_running()
    {
        auto* function = find<U::UFunction>(STR("/Script/Engine.GameplayStatics:SetGamePaused"));
        auto* context = field<U::FObjectProperty>(function, STR("WorldContextObject"));
        auto* paused = field<U::FBoolProperty>(function, STR("bPaused"));
        auto* result = bool_result(function, sizeof(U::UObject*) + 1);
        constexpr auto excluded = U::CPF_OutParm | U::CPF_ReturnParm | U::CPF_ReferenceParm;
        if (!context || !paused || !result || context->GetOffset_Internal() != 0 ||
            paused->GetOffset_Internal() != sizeof(U::UObject*) || function->GetNumParms() != 3 ||
            !function->HasAllFunctionFlags(U::FUNC_Native | U::FUNC_Static) ||
            !function->GetFunc() ||
            !context->HasAllPropertyFlags(U::CPF_Parm) || context->HasAnyPropertyFlags(excluded) ||
            !paused->HasAllPropertyFlags(U::CPF_Parm) || paused->HasAnyPropertyFlags(excluded) ||
            function->GetParmsSize() < sizeof(U::UObject*) + 2 ||
            function->GetParmsSize() > 2 * sizeof(U::UObject*)) return;
        keep_running_hook = function->RegisterPreHook(
            [context, paused](U::UnrealScriptFunctionCallableContext& call, void*) {
                if (!U::IsInGameThreadRaw() || !installed.load(std::memory_order_acquire) || !native_scene ||
                    native_scene->identity.role != Role::host ||
                    call.TheStack.Node() != set_game_paused.Get()) return;
                auto* parameters = call.TheStack.Locals();
                if (!parameters || !paused->GetPropertyValueInContainer(parameters)) return;
                auto* widget = context->GetObjectPropertyValue(context->ContainerPtrToValuePtr<void>(parameters));
                const auto& scene = *native_scene;
                if (exact(widget, pause_path) && scene.seat.current(scene.identity) &&
                    pause_belongs(widget, scene.seat) && host_unpaused(scene.seat.world.Get()))
                    paused->SetPropertyValueInContainer(parameters, false);
            });
        if (keep_running_hook != U::InvalidCallbackId) set_game_paused = function;
    }

    struct Exit
    {
        Lease lease;
        Seat seat;
        U::FWeakObjectPtr pause;
        Intent intent;
        Clock::time_point expires;
        bool cleanup_only{};
        bool closed{};
    };

    std::optional<Exit> pending, published;
    std::uint64_t serial{};
    std::array<Hooks::GlobalCallbackId, 3> hooks{Hooks::ERROR_ID, Hooks::ERROR_ID, Hooks::ERROR_ID};
    U::FName quit_event{}, save_event{}, travel_event{};

    void clear_native_scene(Role role)
    {
        if (!U::IsInGameThreadRaw() || !native_scene || native_scene->identity.role != role) return;
        const auto scene = native_scene->identity.native_scene;
        if (role == Role::host) clear_steam_button();
        clear_party_options();
        native_scene.reset();
        // Retain the binding as a tombstone and invalidate its pending receipt.
        if (binding && binding->native_scene == scene)
        {
            bound = false;
            std::lock_guard lock(offer_mutex);
            if (offer.role == role && offer.token == binding->token) retire_bound_offer();
            if (role == Role::host && steam_offer.token == binding->token) steam_offer = {};
        }
        if (pending && pending->lease.native_scene == scene) pending.reset();
        if (published && published->lease.native_scene == scene) published.reset();
    }

    std::optional<ExitInput::PauseOffer> observe_native_scene(Role role, U::UWorld* world, U::UObject* driver,
        U::UObject* server, U::UObject* controller, U::UObject* pawn)
    {
        if (!installed.load(std::memory_order_acquire) || !U::IsInGameThreadRaw()) return {};
        if (native_scene && native_scene->identity.role != role) return {};
        if (!world || !driver || !controller || !pawn || (role == Role::client) != (server != nullptr))
        {
            clear_native_scene(role);
            return {};
        }
        if (!native_scene || native_scene->seat.world.Get() != world || native_scene->seat.driver.Get() != driver ||
            native_scene->seat.connection.Get() != server || native_scene->seat.controller.Get() != controller ||
            native_scene->seat.pawn.Get() != pawn)
        {
            clear_native_scene(role);
            Lease identity{{}, role, address(world), address(controller), address(pawn), ++native_scene_serial};
            Seat seat;
            if (!seat.bind(world, identity) || seat.driver.Get() != driver || seat.connection.Get() != server) return {};
            native_scene.emplace(NativeScene{std::move(identity), std::move(seat)});
        }
        const auto pause = bind_offer(native_scene->identity);
        if (role == Role::host) sync_steam_button(*native_scene, pause);
        sync_party_options(*native_scene);
        return pause;
    }

    void intercept(Iteration& call, U::UObject* widget, U::UFunction* function, bool party_press, void* args)
    {
        if (!installed.load(std::memory_order_acquire) || !U::IsInGameThreadRaw() ||
            !function) return;
        if (call.OriginalFunctionCallPrevented() && function->GetFName() != travel_event) return;
        if (widget && party_options.menu.Get() &&
            (widget == party_options.button.Get() || std::ranges::any_of(party_options.controls,
                [widget](const auto& control) { return widget == control.Get(); })))
        {
            if (party_press) observe_party_options_press(widget, function);
            return;
        }
        if (widget && steam_button.state != SteamInvite::hidden && widget == steam_button.widget.Get())
        {
            // The stock callback still owns its sound, focus, and button presentation.
            observe_steam_press(widget, function);
            return;
        }
        const auto name = function->GetFName();
        // The last page of the stock escape screen requests a solo title
        // load. Route only that request through the current co-op exit lease.
        // Earlier pages and ordinary zone travel must never count as consent.
        if (name == travel_event && args && native_scene && widget == native_scene->seat.instance.Get() &&
            function == script(instance_path, STR("Prep_OpenNextLevel")) &&
            silverfish::campaign_escape::state(native_scene->seat.controller.Get()) ==
                silverfish::campaign_escape::Menu::escaped)
        {
            auto* level = silverfish::weather_reflection::field<U::FSoftObjectProperty>(function, STR("Level"));
            if (!level || !level->HasAnyPropertyFlags(U::CPF_Parm) || level->GetOffset_Internal() != 0 ||
                level->GetSize() != sizeof(U::FSoftObjectPtr)) return;
            const auto asset = level->ContainerPtrToValuePtr<U::FSoftObjectPtr>(args)->ToSoftObjectPath().GetAssetPathString();
            if (RC::StringViewType{*asset} != STR("/Game/Classes/Maps/MainMenu_P.MainMenu_P")) return;
            const auto lease = read_lease();
            if (!lease || lease->native_scene != native_scene->identity.native_scene ||
                !native_scene->seat.current(*lease) || serial >= max_serial) return;
            if (!call.OriginalFunctionCallPrevented()) call.PreventOriginalFunctionCall();
            if (call.OriginalFunctionCallPrevented() && publish(*lease, serial + 1, Intent::quit_to_menu))
                ++serial;
            return;
        }
        if (name != quit_event && name != save_event) return;
        auto lease = read_lease();
        if ((!lease && !published && !native_scene) || !exact(widget, pause_path)) return;
        const auto intent = name == quit_event ? Intent::quit_to_menu : Intent::save_and_quit;
        if (function != script(pause_path, intent == Intent::quit_to_menu ? quit_name : save_name) ||
            function->GetNumParms() != 0 || function->GetParmsSize() != 0 || function->GetReturnProperty()) return;

        const auto now = Clock::now();
        const bool repeat = published && published->expires > now &&
            (!lease || published->lease == *lease) &&
            published->seat.world.Get() == widget->GetWorld() &&
            published->seat.current(published->lease);
        if (!lease && repeat) lease = published->lease;
        // A scoped native seat may be waiting for a fresh worker offer.
        // Preserve its explicit checkpoint path even during that gap.
        const auto* identity = lease ? &*lease : nullptr;
        if (!identity && native_scene) identity = &native_scene->identity;
        if (!identity) return;
        Seat seat;
        if (identity->native_scene)
        {
            if (!native_scene || native_scene->identity.native_scene != identity->native_scene ||
                !native_scene->seat.current(*identity)) return;
            seat = native_scene->seat;
        }
        else if (!seat.bind(widget->GetWorld(), *identity)) return;
        if (!pause_belongs(widget, seat) ||
            object_field(widget, STR("As Game Instance FP")) != seat.instance.Get()) return;
        ObjectArray stack(seat.controller.Get(), STR("MenuStack"));
        const int count = stack.size();
        if (count < 1 || count > 32 || stack.count(widget) != 1) return;
        auto* top = stack.at(count - 1);
        if (intent == Intent::save_and_quit)
        {
            if (top != widget || !mounted(widget)) return;
        }
        else if (count < 2 || stack.at(count - 2) != widget || !exact(top, confirm_path) || stack.count(top) != 1 ||
            !confirmation_context(top, seat) || !mounted(top) || !bool_field(top, STR("Dismissed"), true) ||
            !confirm_binds(top, widget)) return;

        // Both callbacks must be stopped before the stock save or level preparation can run.
        call.PreventOriginalFunctionCall();
        if (!call.OriginalFunctionCallPrevented() || !lease || pending || serial >= max_serial) return;
        const bool cleanup_only = published && published->lease == *lease;
        pending = Exit{std::move(*lease), seat, U::FWeakObjectPtr{widget}, intent, now + pending_limit, cleanup_only};
    }

    void tick()
    {
        if (!installed.load(std::memory_order_acquire) || !U::IsInGameThreadRaw() || !pending) return;
        const auto now = Clock::now();
        auto& exit = *pending;
        const auto lease = read_lease();
        if (now >= exit.expires || (lease && *lease != exit.lease) || !exit.seat.current(exit.lease))
        {
            pending.reset();
            return;
        }
        const bool repeat_cleanup = exit.cleanup_only && published && published->expires > now;
        if (!lease && !repeat_cleanup) { pending.reset(); return; }
        auto* controller = exit.seat.controller.Get();
        auto* menu = exit.pause.Get();
        ObjectArray stack(controller, STR("MenuStack"));
        const int count = stack.size();
        if (count < 0 || count > 32) return;
        if (!exit.closed)
        {
            // The stock confirmation click must finish its own stock CloseMenu first.
            if (!menu || count == 0 || stack.at(count - 1) != menu || stack.count(menu) != 1 ||
                !pause_belongs(menu, exit.seat) || !mounted(menu)) return;
            if (!stock_close(controller))
            {
                pending.reset();
                return;
            }
            exit.closed = true;
            return;
        }
        if ((menu && (stack.count(menu) != 0 ||
            widget_status(menu, STR("/Script/UMG.Widget:IsInViewport")) != false)) ||
            (exit.lease.role == Role::host && !host_unpaused(exit.seat.world.Get()))) return;

        if (exit.cleanup_only)
        {
            pending.reset();
            return;
        }

        if (!publish(exit.lease, serial + 1, exit.intent)) return;
        ++serial;
        exit.expires = now + repeat_limit;
        published = std::move(pending);
        pending.reset();
    }
}

extern "C" __declspec(dllexport) int SilverfishPauseOfferV1(const char* token, unsigned role)
{
    std::lock_guard lock(offer_mutex);
    if (!role)
    {
        offer = {};
        steam_offer = {};
        return 1;
    }
    if (!installed.load(std::memory_order_acquire) ||
        (role != static_cast<unsigned>(Role::host) && role != static_cast<unsigned>(Role::client)) ||
        !token || strnlen_s(token, 33) != 32 || !exact_token(std::string_view{token, 32})) return 0;
    if (retired_offer_token == token) return -1;
    const auto seat = static_cast<Role>(role);
    if (offer.token != token || offer.role != seat)
    {
        offer = Offer{token, seat};
        steam_offer = {};
    }
    offer.expires = Clock::now() + lease_limit;
    return 1;
}

extern "C" __declspec(dllexport) int SilverfishPauseTakeV1(const char* token, unsigned role, std::uint64_t* press)
{
    std::lock_guard lock(offer_mutex);
    // The serialized worker may have been waiting for a normal save when the native press arrived.
    if (!token || !press || offer.token.empty() || offer.token != token || role != static_cast<unsigned>(offer.role) ||
        !offer.press || offer.taken || Clock::now() >= offer.expires + 2 * lease_limit) return 0;
    offer.taken = true;
    *press = offer.press;
    return static_cast<int>(offer.intent);
}

extern "C" __declspec(dllexport) int SilverfishPauseSteamOfferV1(const char* token, unsigned status)
{
    std::lock_guard lock(offer_mutex);
    if (!status) { steam_offer = {}; return 1; }
    if (!installed.load(std::memory_order_acquire) || status > static_cast<unsigned>(SteamInvite::overlay) ||
        !token || strnlen_s(token, 33) != 32 || !active_steam_offer(std::string_view{token, 32})) return 0;
    if (steam_offer.token != token) steam_offer = SteamOffer{token};
    steam_offer.state = static_cast<SteamInvite>(status);
    if (steam_offer.state == SteamInvite::opening) steam_offer.pressed = false;
    return 1;
}

extern "C" __declspec(dllexport) int SilverfishPauseSteamTakeV1(const char* token)
{
    std::lock_guard lock(offer_mutex);
    if (!token || strnlen_s(token, 33) != 32 || steam_offer.token != token ||
        !active_steam_offer(std::string_view{token, 32}) || steam_offer.state == SteamInvite::opening) return 0;
    return std::exchange(steam_offer.pressed, false) ? 1 : 0;
}

namespace silverfish::native_session_exit_input
{
    const PartyHudPreferences& party_hud_preferences()
    {
        return preferences;
    }

    std::optional<PauseOffer> observe_host(U::UWorld* world, U::UObject* driver,
        U::UObject* controller, U::UObject* pawn)
    {
        return observe_native_scene(Role::host, world, driver, nullptr, controller, pawn);
    }

    std::optional<PauseOffer> observe_guest(U::UWorld* world, U::UObject* driver, U::UObject* server,
        U::UObject* controller, U::UObject* pawn)
    {
        return observe_native_scene(Role::client, world, driver, server, controller, pawn);
    }

    void clear_host()
    {
        clear_native_scene(Role::host);
    }

    void clear_guest()
    {
        clear_native_scene(Role::client);
    }

    void register_lua(Lua& lua)
    {
        lua.register_function("SilverfishBindStockPauseExit", bind_scene);
        lua.register_function("SilverfishReadNativePauseDriver", read_pause_driver);
    }

    void install_hooks()
    {
        if (installed.load(std::memory_order_acquire) || !enabled(L"SILVERFISH_COOP_EMBEDDED_ENGINE") ||
            !enabled(L"SILVERFISH_COOP_NATIVE_ZONE")) return;
        travel_event = U::FName{STR("Prep_OpenNextLevel"), U::FNAME_Add};
        quit_event = U::FName{quit_name, U::FNAME_Add};
        save_event = U::FName{save_name, U::FNAME_Add};
        hooks[0] = Hooks::RegisterProcessEventPreCallback(
            [](Iteration& call, U::UObject* widget, U::UFunction* function, void* args) {
                intercept(call, widget, function, true, args);
            }, {false, false, owner, STR("Route exact stock Pause exit input")});
        hooks[1] = Hooks::RegisterProcessLocalScriptFunctionPreCallback(
            [](Iteration& call, U::UObject* widget, U::FFrame& frame, void*) {
                if (widget == frame.Object()) intercept(call, widget, frame.Node(), false, frame.Locals());
            }, {false, false, owner, STR("Route exact Blueprint Pause exit input")});
        hooks[2] = Hooks::RegisterEngineTickPreCallback(
            [](Iteration&, U::UEngine*, float, bool) { tick(); },
            {false, false, owner, STR("Commit exact stock Pause exit intent")});
        for (const auto hook : hooks)
        {
            if (hook != Hooks::ERROR_ID) continue;
            uninstall_hooks();
            return;
        }
        if (enabled(L"SILVERFISH_COOP_NATIVE_HOST_STATUS") || enabled(L"SILVERFISH_COOP_NATIVE_SELECTABLE_ROLE"))
            install_keep_running();
        installed.store(true, std::memory_order_release);
    }

    void uninstall_hooks()
    {
        installed.store(false, std::memory_order_release);
        for (auto& hook : hooks)
        {
            if (hook != Hooks::ERROR_ID) Hooks::UnregisterCallback(hook);
            hook = Hooks::ERROR_ID;
        }
        if (keep_running_hook != U::InvalidCallbackId)
        {
            if (auto* function = U::Cast<U::UFunction>(set_game_paused.Get()))
                function->UnregisterHook(keep_running_hook);
            keep_running_hook = U::InvalidCallbackId;
            set_game_paused.Reset();
        }
        if (U::IsInGameThreadRaw())
        {
            clear_host();
            clear_guest();
            pending.reset();
            published.reset();
            binding.reset();
            bound = false;
        }
        std::lock_guard lock(offer_mutex);
        offer = {};
        steam_offer = {};
        retired_offer_token.clear();
    }
}

#include "title_menu.hpp"

#include "save_scope.hpp"
#include "title_startup.hpp"
#include "title_surface.hpp"
#include "title_form_exchange.hpp"
#include "title_guest_creator.hpp"

#include <array>
#include <chrono>
#include <exception>

#include <LuaMadeSimple/LuaMadeSimple.hpp>
#include <LuaType/LuaAActor.hpp>
#include <LuaType/LuaUWorld.hpp>
#include <Unreal/AActor.hpp>
#include <Unreal/CoreUObject/UObject/Class.hpp>
#include <Unreal/FFrame.hpp>
#include <Unreal/FWeakObjectPtr.hpp>
#include <Unreal/Hooks/Hooks.hpp>
#include <Unreal/UnrealInitializer.hpp>
#include <Unreal/World.hpp>
#include <Windows.h>

namespace menu = silverfish::native_title_menu;

namespace
{
    namespace U = RC::Unreal;
    namespace H = U::Hook;
    namespace title = silverfish::native_title_entry;
    namespace surface = silverfish::native_title_surface;
    namespace forms = silverfish::native_title_forms;
    using Clock = std::chrono::steady_clock;
    using Lua = RC::LuaMadeSimple::Lua;

    enum class Page { modes, singleplayer, multiplayer, form, handoff, scripted, unavailable };
    constexpr std::array page_names{"modes", "singleplayer", "multiplayer", "form", "handoff", "scripted", "unavailable"};
    constexpr std::array mode_buttons{
        surface::Choice{"singleplayer", "Singleplayer"}, surface::Choice{"multiplayer", "Multiplayer"},
        surface::Choice{"quit", "Quit"}
    };
    constexpr std::array back_button{surface::Choice{"modes", "Back"}};
    constexpr std::array multiplayer_buttons{
        surface::Choice{"host", "Host Game"}, surface::Choice{"join", "Join by Direct IP"},
        surface::Choice{"steam-public", "Public Steam Lobbies"}, surface::Choice{"release-update", "Update Available"}
    };
    constexpr unsigned int can_host = 1, can_join = 2, public_steam = 4, release_update = 8;
    constexpr std::wstring_view add_menu_path =
        STR("/Game/Classes/Player/PlayerControler_FP.PlayerControler_FP_C:AddMenu");

    surface::Surface view;
    U::FWeakObjectPtr world, controller, stock_menu;
    Page page = Page::modes;
    unsigned int offer{};
    std::string route;
    std::optional<forms::Page> form_page;
    Clock::time_point next_probe{};
    H::GlobalCallbackId script_hook = H::ERROR_ID, event_hook = H::ERROR_ID;
    bool rendering{}, native_forms{}, form_lease_open{}, awaiting_title = true;

    bool belongs_to(const title::Input& input)
    {
        return world.Get() == input.world && controller.Get() == input.controller && stock_menu.Get();
    }

    void reset()
    {
        view.clear();
        if (form_lease_open) forms::retire();
        form_lease_open = false;
        world = controller = stock_menu = U::FWeakObjectPtr{};
        offer = 0;
        route.clear();
        form_page.reset();
        page = Page::modes;
        next_probe = {};
    }

    bool render(const title::Input& input, Page next, std::string_view focus = {})
    {
        if (rendering) return false;
        rendering = true;
        bool ok{};
        switch (next)
        {
        case Page::modes:
            ok = view.render(input, {"Project Silverfish", {}, mode_buttons, focus.empty() ? "singleplayer" : focus});
            break;
        case Page::singleplayer:
            ok = view.render_stock_back(input);
            break;
        case Page::multiplayer:
        {
            std::array<surface::Choice, multiplayer_buttons.size() + 1> choices;
            std::size_t count{};
            for (std::size_t i = 0; i < multiplayer_buttons.size(); ++i)
                if (offer & (1u << i)) choices[count++] = multiplayer_buttons[i];
            choices[count++] = back_button.front();
            ok = view.render(input, {"Multiplayer", offer ? "" : "Starting multiplayer…",
                std::span{choices}.first(count), focus.empty() ? choices.front().key : focus});
            break;
        }
        case Page::handoff:
        case Page::form:
        case Page::scripted:
        case Page::unavailable:
            break;
        }
        if (ok)
        {
            page = next;
            form_page.reset();
        }
        rendering = false;
        return ok;
    }

    void mount(const title::Input& input)
    {
        if (rendering || belongs_to(input) || silverfish::native_save_scope::active()) return;
        const auto stock = title::observe(input);
        if (!stock || !stock->ready()) return;
        reset();
        world = input.world;
        controller = input.controller;
        stock_menu = stock->menu;
        awaiting_title = false;
        if (!render(input, Page::modes)) page = Page::unavailable;
        else if (native_forms)
        {
            forms::mount();
            form_lease_open = true;
        }
    }

    void on_event(U::UObject* object, U::UFunction* function)
    {
        if (!U::IsInGameThreadRaw() || rendering || !object || !function) return;
        if (world.Get())
        {
            if (page != Page::scripted && page != Page::unavailable)
                (void)view.capture_press(object, function);
            return;
        }
        if (!awaiting_title || !U::UnrealInitializer::ShouldUseHashTables()) return;
        static const U::FName add_menu{STR("AddMenu"), U::FNAME_Add};
        if (function->GetNamePrivate() != add_menu || function->GetPathName() != add_menu_path ||
            object->GetClassPrivate() != function->GetOuterPrivate()) return;
        auto* active_world = static_cast<U::AActor*>(object)->GetWorld();
        mount({active_world, object, title::Phase::ready});
    }

    bool change_offer(const title::Input& input, unsigned int next)
    {
        if (offer == next) return true;
        const auto previous = offer;
        offer = next;
        if (page == Page::handoff)
        {
            for (std::size_t i = 0; i < multiplayer_buttons.size(); ++i)
                if (route == multiplayer_buttons[i].key && !(offer & (1u << i)))
                {
                    route.clear();
                    return render(input, Page::multiplayer);
                }
        }
        if (page != Page::multiplayer) return true;
        const auto focus = next == (previous | release_update) ? view.focused(input) : std::nullopt;
        if (render(input, page, focus.value_or(""))) return true;
        offer = previous;
        return false;
    }

    bool dispatch(const title::Input& input, std::string_view key)
    {
        if (page == Page::form && form_page)
        {
            // The mounted widget owns the values, including any typed password.
            const auto values = view.field_values(input);
            return values && forms::enqueue(form_page->key, key, *values);
        }
        if (key == "modes")
            return render(input, Page::modes, page == Page::singleplayer ? "singleplayer" : "multiplayer");
        if (page == Page::modes)
        {
            if (key == "quit") return view.activate_stock_quit(input);
            if (key == "multiplayer") return render(input, Page::multiplayer);
            if (key == "singleplayer" && title::refresh_singleplayer(input).empty())
                return render(input, Page::singleplayer);
            return false;
        }
        if (page != Page::multiplayer) return false;
        for (std::size_t i = 0; i < multiplayer_buttons.size(); ++i)
        {
            if ((offer & (1u << i)) && key == multiplayer_buttons[i].key)
            {
                if (native_forms) return forms::enqueue("multiplayer", key);
                route.assign(key);
                page = Page::handoff;
                return true;
            }
        }
        return false;
    }

    void apply_form(const title::Input& input, forms::Update update)
    {
        using Kind = forms::Update::Kind;
        if (update.kind == Kind::guest_creator)
        {
            if (page == Page::form && form_page && form_page->key == "join-catalogue")
            {
                page = Page::handoff;
                silverfish::native_title_guest_creator::begin(input, update.scope, update.attempt);
            }
            return;
        }
        if (update.kind == Kind::launch)
        {
            if (page == Page::form) page = Page::handoff;
            return;
        }
        if (update.kind == Kind::back)
        {
            if (page == Page::form || page == Page::handoff) (void)render(input, Page::multiplayer);
            return;
        }
        auto& model = *update.page;
        const bool portrait_refresh = page == Page::form && form_page &&
            (model.key == "join-catalogue" || model.key == "host-characters") &&
            form_page->key == model.key && form_page->heading == model.heading && form_page->note == model.note &&
            model.fields.empty() && form_page->fields.empty() &&
            std::ranges::equal(form_page->choices, model.choices, [](const auto& old, const auto& next) {
                return old.key == next.key && old.label == next.label && old.detail == next.detail;
            }) &&
            !std::ranges::equal(form_page->choices, model.choices, {}, &forms::Choice::avatar, &forms::Choice::avatar);
        // A portrait can arrive on the same tick as a stock button press.
        if (portrait_refresh)
        {
            if (const auto pressed = view.take_press(input); pressed && dispatch(input, *pressed)) return;
        }
        const auto focus = portrait_refresh ? view.focused(input) : std::nullopt;
        std::vector<surface::Choice> choices;
        std::vector<surface::Field> fields;
        choices.reserve(model.choices.size());
        fields.reserve(model.fields.size());
        for (const auto& choice : model.choices) choices.push_back({choice.key, choice.label, choice.avatar, choice.detail});
        for (const auto& field : model.fields) fields.push_back({field.key, field.label, field.value, field.password});
        rendering = true;
        const bool mounted = view.render(input, {model.heading, model.note, choices, focus.value_or(model.focus), fields});
        rendering = false;
        if (mounted)
        {
            page = Page::form;
            form_page = std::move(model);
        }
        else if (!portrait_refresh)
        {
            (void)render(input, Page::multiplayer);
        }
    }

    std::optional<title::Input> script_input(const Lua& lua, int arguments)
    {
        auto* state = lua.get_lua_state();
        if (native_forms || (script_hook == H::ERROR_ID && event_hook == H::ERROR_ID) || !U::IsInGameThreadRaw() ||
            lua_gettop(state) != arguments || !luaL_testudata(state, 1, "UWorld") || !luaL_testudata(state, 2, "AActor"))
            return {};
        const title::Input input{lua.get_userdata<RC::LuaType::UWorld>(1, true).get_remote_cpp_object(),
            lua.get_userdata<RC::LuaType::AActor>(2, true).get_remote_cpp_object(), title::Phase::ready};
        if (!belongs_to(input) && awaiting_title) mount(input);
        return belongs_to(input) ? std::optional{input} : std::nullopt;
    }

    int lua_offer(const Lua& lua)
    {
        auto* state = lua.get_lua_state();
        const auto input = script_input(lua, 3);
        if (!input || page == Page::scripted || page == Page::unavailable || !lua_isinteger(state, 3)) return 0;
        const auto bits = lua_tointeger(state, 3);
        if (bits < 0 || bits > (can_host | can_join | public_steam)
            || ((bits & public_steam) && !(bits & can_join))) return 0;
        if (!change_offer(*input, static_cast<unsigned int>(bits))) return 0;
        lua_pushboolean(state, true);
        return 1;
    }

    int lua_take_route(const Lua& lua)
    {
        const auto input = script_input(lua, 2);
        if (!input || page != Page::handoff || route.empty()) return 0;
        lua.set_string(route);
        return 1;
    }

    int lua_to_script(const Lua& lua)
    {
        auto* state = lua.get_lua_state();
        const auto input = script_input(lua, 2);
        const auto stock = input ? title::observe(*input) : std::nullopt;
        if (!stock || !stock->ready() || stock->menu != stock_menu.Get() || page == Page::scripted) return 0;
        route.clear();
        view.clear();
        page = Page::scripted;
        lua_pushboolean(state, true);
        return 1;
    }
}

bool menu::enabled()
{
    wchar_t value[2]{};
    return forms::enabled() ||
        (GetEnvironmentVariableW(L"SILVERFISH_COOP_NATIVE_TITLE_MENU", value, 2) == 1 && value[0] == L'1');
}

void menu::install_hooks()
{
    if (!enabled() || script_hook != H::ERROR_ID || event_hook != H::ERROR_ID) return;
    native_forms = forms::enabled();
    script_hook = H::RegisterProcessLocalScriptFunctionPostCallback(
        [](auto&, U::UObject* object, U::FFrame& frame, void*) { on_event(object, frame.Node()); },
        {false, true, STR("SilverfishCoopNative"), STR("Mount native title after stock AddMenu")});
    event_hook = H::RegisterProcessEventPostCallback(
        [](auto&, U::UObject* object, U::UFunction* function, void*) { on_event(object, function); },
        {false, true, STR("SilverfishCoopNative"), STR("Capture native title control presses")});
}

void menu::uninstall_hooks()
{
    if (native_forms) forms::retire();
    if (script_hook != H::ERROR_ID) H::UnregisterCallback(script_hook);
    if (event_hook != H::ERROR_ID) H::UnregisterCallback(event_hook);
    script_hook = event_hook = H::ERROR_ID;
}

void menu::travel(bool entering_title)
{
    if (rendering) return;
    reset();
    awaiting_title = entering_title;
}

void menu::observe_stock_title(const title::Input& input)
{
    // An engine fallback can restore the stock title without arming the menu's travel probe.
    if (!awaiting_title && (script_hook != H::ERROR_ID || event_hook != H::ERROR_ID) && !belongs_to(input))
        mount(input);
}

void menu::tick(U::UEngine* engine)
{
    if (script_hook == H::ERROR_ID && event_hook == H::ERROR_ID) return;
    if (rendering || !U::IsInGameThreadRaw()) return;
    if (!world.Get())
    {
        if (!awaiting_title) return;
        const auto now = Clock::now();
        if (now < next_probe) return;
        next_probe = now + std::chrono::milliseconds{250};
        if (const auto input = silverfish::native_title_startup::command_context(engine)) mount(*input);
        return;
    }
    if (page == Page::scripted || page == Page::unavailable) return;
    const title::Input input{static_cast<U::UWorld*>(world.Get()), controller.Get(), title::Phase::ready};
    if (!input.controller || !stock_menu.Get())
    {
        travel(true);
        return;
    }
    if (native_forms)
    {
        if (silverfish::native_save_scope::active())
        {
            if (form_lease_open) forms::retire();
            form_lease_open = false;
            return;
        }
        if (!form_lease_open)
        {
            const auto stock = title::observe(input);
            if (!stock || !stock->ready() || stock->menu != stock_menu.Get()) return;
            forms::mount();
            form_lease_open = true;
        }
        (void)change_offer(input, forms::offered());
        if (auto update = forms::take_update()) apply_form(input, std::move(*update));
        if (auto fixture = forms::take_fixture())
        {
            bool accepted{};
            if (form_lease_open && page != Page::handoff && !silverfish::native_save_scope::active())
            {
                const auto stock = title::observe(input);
                if (stock && stock->ready() && stock->menu == stock_menu.Get())
                {
                    using Action = forms::FixtureCommand::Action;
                    const bool set = fixture->action == Action::set;
                    const std::array<std::string_view, 3> args{
                        set ? "set" : fixture->action == Action::avatar ? "avatar" : "click", fixture->key, fixture->value};
                    try { accepted = fixture_command(std::span{args}.first(set ? 3 : 2), input); }
                    catch (const std::exception&) {} // Reject the fixture if a reflected title control fails.
                }
            }
            forms::finish_fixture(*fixture, accepted);
        }
    }
    if (page != Page::handoff)
    {
        if (const auto pressed = view.take_press(input)) (void)dispatch(input, *pressed);
        (void)view.reflow(input);
    }
}

std::string menu::status_rows(bool stock_observation)
{
    if (!world.Get() || !controller.Get() || !stock_menu.Get())
    {
        if (!enabled()) return {};
        if (script_hook == H::ERROR_ID && event_hook == H::ERROR_ID)
            return "native-title-menu\tunavailable\t-\t-\thooks_unavailable\n";
        return awaiting_title ? "native-title-menu\tunavailable\t-\t-\tawaiting_stock_menu\n"
            : "native-title-menu\tunavailable\t-\t-\tno_title_seat\n";
    }
    const title::Input input{static_cast<U::UWorld*>(world.Get()), controller.Get(), title::Phase::ready};
    const auto focus = view.focused(input);
    std::string row = "native-title-menu\t";
    row.append(page_names[static_cast<std::size_t>(page)]).append("\t").append(focus.value_or("-")).append("\t");
    if (page == Page::modes) row.append("singleplayer,multiplayer,quit");
    else if (page == Page::singleplayer) row.append("modes");
    else if (page == Page::form && form_page)
    {
        for (std::size_t i = 0; i < form_page->choices.size(); ++i)
        {
            if (i) row.push_back(',');
            row.append(form_page->choices[i].key);
        }
        row.push_back('\t');
        row.append(form_page->key);
    }
    else if (page == Page::multiplayer || page == Page::handoff)
    {
        for (std::size_t i = 0; i < multiplayer_buttons.size(); ++i)
            if (offer & (1u << i)) row.append(multiplayer_buttons[i].key).append(",");
        row.append("modes");
    }
    else row.append("-");
    if (page == Page::unavailable) row.append("\t").append(view.last_failure());
    row.append("\n");
    if (stock_observation)
    {
        if (const auto stock = view.stock_navigation(input))
            row.append("native-title-menu-stock\t").append(stock->first ? "1\t" : "0\t")
                .append(stock->second ? "1\n" : "0\n");
    }
    return row;
}

bool menu::fixture_command(std::span<const std::string_view> args, const title::Input& input)
{
    if (args.empty() || !belongs_to(input) || page == Page::scripted) return false;
    const auto press = [&](std::string_view key) {
        if (key == "quit" || !view.press_fixture(input, key)) return false;
        const auto action = view.take_press(input);
        return action && dispatch(input, *action);
    };
    if (args.size() == 1)
    {
        if (args[0] == "observe") return view.stock_navigation(input).has_value();
        if (args[0] == "navigation") return view.navigation_fixture(input);
        if (args[0] == "offer") return !native_forms && page == Page::multiplayer && change_offer(input, can_host | can_join);
        if (args[0] == "activate")
        {
            const auto focus = view.focused(input);
            return focus && press(*focus);
        }
    }
    if (args.size() == 3 && args[0] == "set" && page == Page::form)
        return view.set_field_fixture(input, args[1], args[2]);
    if (args.size() != 2 || args[1] == "quit") return false;
    if (args[0] == "avatar" && page == Page::form) return view.avatar_fixture(input, args[1]);
    if (args[0] == "focus") return view.focus(input, args[1]);
    return args[0] == "click" && press(args[1]);
}

void menu::register_lua(Lua& lua)
{
    lua.register_function("SilverfishSetNativeTitleMenuOffer", lua_offer);
    lua.register_function("SilverfishTakeNativeTitleMenuRoute", lua_take_route);
    lua.register_function("SilverfishReleaseNativeTitleMenu", lua_to_script);
}

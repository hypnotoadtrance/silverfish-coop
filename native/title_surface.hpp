#pragma once

#include "title_entry.hpp"

#include <memory>
#include <span>
#include <utility>

namespace RC::Unreal { class UFunction; }

namespace silverfish::native_title_surface
{
    struct Choice
    {
        std::string_view key, label;
    };

    struct Page
    {
        std::string_view heading, note;
        std::span<const Choice> choices;
        std::string_view focus;
    };

    // Operations and destruction of the mounted view belong to the game thread.
    // The caller owns navigation and dispatches the key after the event unwinds.
    class Surface
    {
    public:
        Surface();
        ~Surface();
        Surface(const Surface&) = delete;
        Surface& operator=(const Surface&) = delete;

        bool render(const native_title_entry::Input& input, const Page& page);
        bool render_stock_back(const native_title_entry::Input& input);
        std::string_view last_failure() const noexcept { return failure; }
        void clear();
        bool mounted(const native_title_entry::Input& input) const;
        bool reflow(const native_title_entry::Input& input);
        bool focus(const native_title_entry::Input& input, std::string_view key);
        std::optional<std::string> focused(const native_title_entry::Input& input) const;
        std::optional<std::pair<bool, bool>> stock_navigation(const native_title_entry::Input& input) const;
        bool capture_press(RC::Unreal::UObject* widget, RC::Unreal::UFunction* function);
        std::optional<std::string> take_press(const native_title_entry::Input& input);
        bool press_fixture(const native_title_entry::Input& input, std::string_view key);
        bool activate_stock_quit(const native_title_entry::Input& input);

    private:
        struct State;
        std::unique_ptr<State> active;
        std::string_view failure;
    };
}

#pragma once

#include "title_entry.hpp"

#include <array>
#include <optional>
#include <memory>
#include <span>
#include <utility>
#include <vector>

namespace RC::Unreal { class AActor; class UFunction; }

namespace silverfish::native_title_surface
{
    struct Choice
    {
        std::string_view key, label;
        std::string_view avatar{};
        std::string_view detail{};
    };

    struct Field
    {
        std::string_view key, label, value;
        bool password{};
    };

    struct Page
    {
        std::string_view heading, note;
        std::span<const Choice> choices;
        std::string_view focus;
        std::span<const Field> fields{};
    };

    // Reuse the stock button in a stock menu's vertical panel. The caller owns the menu scope.
    RC::Unreal::UObject* append_stock_button(RC::Unreal::UObject* controller, RC::Unreal::UObject* anchor,
        std::string_view label, std::optional<float> font_size = {});
    bool set_stock_button_label(RC::Unreal::UObject* widget, std::string_view label);
    bool update_stock_button(RC::Unreal::UObject* widget, std::string_view label, bool enabled);
    bool is_stock_button_press(RC::Unreal::UObject* widget, RC::Unreal::UFunction* function,
        RC::Unreal::UObject* controller, RC::Unreal::UObject* anchor);
    void remove_stock_button(RC::Unreal::UObject* widget, RC::Unreal::UObject* anchor);
    RC::Unreal::UObject* show_stock_notice(RC::Unreal::UObject* controller, std::string_view message);
    void remove_stock_notice(RC::Unreal::UObject* widget);
    RC::Unreal::UObject* show_stock_travel_cover(RC::Unreal::UWorld* world, RC::Unreal::UObject* controller,
        bool opaque, std::string_view& failure);
    bool stock_travel_cover_mounted(RC::Unreal::UObject* widget);
    void remove_stock_travel_cover(RC::Unreal::UObject* widget);
    bool play_stock_travel_cue(RC::Unreal::UWorld* world);
    enum class ActionPlacement { left, right };
    RC::Unreal::UObject* show_stock_actions(RC::Unreal::UObject* controller, std::string_view message,
        std::span<const std::string_view> labels, std::span<RC::Unreal::UObject*> buttons);
    RC::Unreal::UObject* show_stock_actions(RC::Unreal::UObject* controller, std::string_view message,
        std::span<const std::string_view> labels, std::span<RC::Unreal::UObject*> buttons,
        ActionPlacement placement, RC::Unreal::UObject* style_anchor = nullptr);
    bool focus_stock_button(RC::Unreal::UObject* controller, RC::Unreal::UObject* button);
    bool is_stock_action_press(RC::Unreal::UObject* view, RC::Unreal::UObject* controller,
        RC::Unreal::UObject* button, RC::Unreal::UFunction* function);
    bool press_stock_action_fixture(RC::Unreal::UObject* view, RC::Unreal::UObject* controller,
        RC::Unreal::UObject* button);

    struct PartyRow
    {
        std::string_view name;
        int percent;
        bool downed;
        std::optional<std::array<double, 3>> marker;
        RC::Unreal::AActor* pawn{};
        RC::Unreal::UObject *head{}, *plumage{}, *eye_material{};
    };

    bool party_hud_wants_rows(RC::Unreal::UObject* controller);
    void show_party_hud(RC::Unreal::UObject* controller, std::span<const PartyRow> rows);
    void advance_party_pointers(RC::Unreal::UWorld* world);
    void clear_party_hud();
    // Local Interact only. Independent of the optional party roster.
    bool show_revive_meter(RC::Unreal::UObject* controller, double fraction);
    void clear_revive_meter();
    std::array<unsigned, 3> party_hud_counts();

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
        std::optional<std::vector<std::pair<std::string, std::string>>> field_values(const native_title_entry::Input& input) const;
        std::optional<std::pair<bool, bool>> stock_navigation(const native_title_entry::Input& input) const;
        bool capture_press(RC::Unreal::UObject* widget, RC::Unreal::UFunction* function);
        std::optional<std::string> take_press(const native_title_entry::Input& input);
        bool press_fixture(const native_title_entry::Input& input, std::string_view key);
        bool set_field_fixture(const native_title_entry::Input& input, std::string_view key, std::string_view value);
        bool navigation_fixture(const native_title_entry::Input& input) const;
        bool avatar_fixture(const native_title_entry::Input& input, std::string_view key) const;
        bool activate_stock_quit(const native_title_entry::Input& input);

    private:
        struct State;
        std::unique_ptr<State> active;
        std::string_view failure;
    };
}

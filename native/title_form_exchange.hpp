#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace silverfish::native_title_forms
{
    using Values = std::vector<std::pair<std::string, std::string>>;

    struct Choice { std::string key, label, avatar, detail; };
    struct Field { std::string key, label, value; bool password{}; };

    struct Page
    {
        std::string key, heading, note, focus;
        std::vector<Choice> choices;
        std::vector<Field> fields;
    };

    struct Update
    {
        enum class Kind { page, back, launch, guest_creator } kind;
        std::optional<Page> page;
        std::string scope, attempt;
    };

    struct FixtureCommand
    {
        enum class Action { click, set, avatar };
        std::uint64_t lease, serial;
        std::string key, value;
        Action action{};
    };

    bool enabled();
    void mount();
    void retire();
    unsigned offered();
    bool enqueue(std::string_view page, std::string_view key, std::span<const Values::value_type> values = {});
    std::optional<Update> take_update();
    std::optional<FixtureCommand> take_fixture();
    void finish_fixture(FixtureCommand& command, bool accepted);
}

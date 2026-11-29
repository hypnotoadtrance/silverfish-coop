#pragma once

#include <algorithm>
#include <string_view>

namespace silverfish::content_paths
{
    template <typename Char>
    [[nodiscard]] constexpr bool quest_id(std::basic_string_view<Char> name)
    {
        const auto word = [](Char c) {
            return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                (c >= '0' && c <= '9') || c == '_';
        };
        if (name.empty() || name.size() > 96 || !word(name.front())) return false;
        if (std::ranges::equal(name, std::string_view{"none"}, [](Char c, char lower) {
            return c == lower || c == lower - ('a' - 'A');
        })) return false;
        return std::ranges::all_of(name, [&](Char c) { return word(c) || c == '-' || c == '.'; });
    }

    template <typename Char>
    [[nodiscard]] constexpr bool asset(std::basic_string_view<Char> path, std::size_t limit = 256)
    {
        if (path.size() < 6 || path.size() > limit || path.front() != '/') return false;
        const auto dot = path.find('.');
        if (dot == path.npos || dot + 1 == path.size() || path.find('.', dot + 1) != path.npos) return false;
        const auto package = path.substr(1, dot - 1);
        const auto slash = package.find_last_of('/');
        if (slash == path.npos || package.front() == '/' || package.back() == '/' ||
            std::adjacent_find(package.begin(), package.end(), [](Char a, Char b) {
                return a == '/' && b == '/';
            }) != package.end()) return false;
        return path.substr(dot + 1) == package.substr(slash + 1) &&
            std::ranges::all_of(package, [](Char c) {
                return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                    (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '/';
            });
    }

    template <typename Char>
    [[nodiscard]] constexpr bool item_class(std::basic_string_view<Char> path, std::size_t limit = 256)
    {
        constexpr std::string_view suffix = "_C";
        if (path.size() < 8 || path.size() > limit || path.front() != '/') return false;
        const auto dot = path.find('.');
        if (dot == path.npos || dot + suffix.size() + 1 >= path.size() ||
            path.find('.', dot + 1) != path.npos ||
            !std::ranges::equal(path.substr(path.size() - suffix.size()), suffix)) return false;
        const auto package = path.substr(1, dot - 1);
        const auto slash = package.find_last_of('/');
        if (slash == path.npos || package.front() == '/' || package.back() == '/' ||
            std::adjacent_find(package.begin(), package.end(), [](Char a, Char b) {
                return a == '/' && b == '/';
            }) != package.end()) return false;
        const auto name = package.substr(slash + 1);
        return path.substr(dot + 1, path.size() - dot - 1 - suffix.size()) == name &&
            std::ranges::all_of(package, [](Char c) {
                return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                    (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '/';
            });
    }
}

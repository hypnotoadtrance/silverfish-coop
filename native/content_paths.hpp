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
    [[nodiscard]] constexpr bool asset_token(Char c)
    {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '_' || c == '-';
    }

    template <typename Char>
    [[nodiscard]] constexpr std::basic_string_view<Char> asset_package_leaf(std::basic_string_view<Char> package)
    {
        if (package.empty() || package.front() != '/' || package.back() == '/') return {};
        const auto separator = package.find_last_of('/');
        if (!separator || std::adjacent_find(package.begin(), package.end(), [](Char a, Char b) {
                return a == '/' && b == '/';
            }) != package.end()) return {};
        if (!std::ranges::all_of(package, [](Char c) { return c == '/' || asset_token(c); })) return {};
        return package.substr(separator + 1);
    }

    template <typename Char>
    [[nodiscard]] constexpr bool object_path(std::basic_string_view<Char> path, std::size_t limit)
    {
        if (path.size() < 6 || path.size() > limit) return false;
        const auto dot = path.find('.');
        if (dot == path.npos || asset_package_leaf(path.substr(0, dot)).empty()) return false;
        const auto object = path.substr(dot + 1);
        return !object.empty() && std::ranges::all_of(object, asset_token<Char>);
    }

    template <typename Char>
    [[nodiscard]] constexpr bool asset(std::basic_string_view<Char> path, std::size_t limit = 256)
    {
        if (path.size() < 6 || path.size() > limit) return false;
        const auto dot = path.find('.');
        if (dot == path.npos) return false;
        const auto leaf = asset_package_leaf(path.substr(0, dot));
        return !leaf.empty() && path.substr(dot + 1) == leaf;
    }

    template <typename Char>
    [[nodiscard]] constexpr bool item_class(std::basic_string_view<Char> path, std::size_t limit = 256)
    {
        constexpr std::string_view suffix = "_C";
        if (path.size() < 8 || path.size() > limit ||
            !std::ranges::equal(path.substr(path.size() - suffix.size()), suffix)) return false;
        const auto dot = path.find('.');
        if (dot == path.npos || dot + suffix.size() + 1 >= path.size()) return false;
        const auto leaf = asset_package_leaf(path.substr(0, dot));
        return !leaf.empty() && path.substr(dot + 1, path.size() - dot - 1 - suffix.size()) == leaf;
    }
}

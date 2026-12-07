#pragma once

#include "content_paths.hpp"

#include <optional>
#include <string_view>

namespace silverfish::world_path
{
    // Canonical Unreal long package names. Asset existence is checked separately
    // through each seat's Asset Registry before admitting an unlisted destination.
    template <class Char>
    constexpr bool package(std::basic_string_view<Char> path)
    {
        if (path.empty() || path.front() != '/' || path.back() == '/') return false;
        const auto separator = path.rfind('/');
        if (!separator || path.size() + 1 + path.substr(separator + 1).size() > 180) return false;
        bool after_slash = true;
        for (const auto c : path.substr(1))
        {
            if (c == '/')
            {
                if (after_slash) return false;
                after_slash = true;
                continue;
            }
            if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                  (c >= '0' && c <= '9') || c == '_' || c == '-')) return false;
            after_slash = false;
        }
        return true;
    }

    template <class Char>
    constexpr bool object(std::basic_string_view<Char> path)
    {
        const auto dot = path.find('.');
        if (dot == path.npos) return false;
        const auto name = path.substr(0, dot);
        return package(name) && name.substr(name.rfind('/') + 1) == path.substr(dot + 1);
    }

    struct LevelActorPath
    {
        std::string_view owner, package, leaf;
    };

    inline constexpr std::size_t level_actor_path_limit = 384;

    constexpr std::optional<LevelActorPath> level_actor(std::string_view path)
    {
        constexpr std::string_view separator{":PersistentLevel."};
        if (path.size() > level_actor_path_limit) return {};
        const auto level = path.find(separator);
        if (level == path.npos) return {};
        const auto owner = path.substr(0, level);
        const auto dot = owner.find('.');
        if (dot == owner.npos) return {};
        const auto map = owner.substr(0, dot);
        const auto exported = owner.substr(dot + 1);
        const auto leaf = path.substr(level + separator.size());
        if (!package(map) || exported.empty() || leaf.empty() ||
            !std::ranges::all_of(exported, content_paths::asset_token<char>) ||
            !std::ranges::all_of(leaf, content_paths::asset_token<char>)) return {};
        return LevelActorPath{owner, map, leaf};
    }

    constexpr bool named_level_actor(std::string_view source, std::string_view map, std::string_view type)
    {
        constexpr std::string_view separator = ":PersistentLevel.";
        const auto parent_end = source.find('|');
        const bool streamed = parent_end != source.npos;
        const auto path = streamed ? source.substr(parent_end + 1) : source;
        const auto level_end = path.find(separator);
        if (level_end == path.npos) return false;
        const auto world = path.substr(0, level_end);
        const auto export_start = world.find('.');
        const auto owner = world.substr(0, export_start);
        if (streamed)
        {
            if (source.substr(0, parent_end) != map || !package(map) || owner == map ||
                export_start == world.npos || !package(owner)) return false;
            const auto exported = world.substr(export_start + 1);
            if (exported.empty()) return false;
            if (!std::ranges::all_of(exported, content_paths::asset_token<char>)) return false;
        }
        else if (owner != map || !object(world)) return false;
        const auto name = path.substr(level_end + separator.size());
        if (!name.starts_with(type) || name.size() <= type.size() + 1 || name[type.size()] != '_') return false;
        const auto suffix = name.substr(type.size() + 1);
        if (suffix.size() > 10) return false;
        for (const char c : suffix)
            if (c < '0' || c > '9') return false;
        return true;
    }
}

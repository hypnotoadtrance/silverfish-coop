#pragma once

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

    constexpr bool named_persistent_actor(std::string_view path, std::string_view map, std::string_view type)
    {
        constexpr std::string_view separator = ":PersistentLevel.";
        const auto level_end = path.find(separator);
        if (level_end == path.npos) return false;
        const auto world = path.substr(0, level_end);
        if (!object(world) || world.substr(0, world.find('.')) != map) return false;
        const auto name = path.substr(level_end + separator.size());
        if (!name.starts_with(type) || name.size() <= type.size() + 1 || name[type.size()] != '_') return false;
        const auto suffix = name.substr(type.size() + 1);
        if (suffix.size() > 10) return false;
        for (const char c : suffix)
            if (c < '0' || c > '9') return false;
        return true;
    }
}

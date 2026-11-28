#include "loot_catalog.hpp"
#include "authored_loot_presentation.hpp"
#include "authored_loot_registry.hpp"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <Helpers/String.hpp>
#include <LuaMadeSimple/LuaMadeSimple.hpp>

namespace
{
    namespace catalog = silverfish::authored_loot;
    using Lua = RC::LuaMadeSimple::Lua;
    using AssetText = std::basic_string_view<RC::CharType>;
    using AssetString = std::basic_string<RC::CharType>;

    AssetText map_of(const catalog::Profile& profile)
    {
        const AssetText world{profile.world};
        return world.substr(0, world.rfind('.'));
    }

    AssetText family_of(const catalog::Profile& profile)
    {
        const AssetText path{profile.stock_class->actor_class};
        return path.substr(path.rfind('.') + 1);
    }

    struct Index
    {
        // Store views into the generated registry rather than copying its
        // names into a second catalog or materializing Lua profile tables.
        std::unordered_map<AssetText, const catalog::Profile*> actors;
        std::unordered_map<AssetText, std::vector<lua_Integer>> maps;

        Index()
        {
            actors.reserve(catalog::profiles.size());
            maps.reserve(catalog::worlds.size());
            for (const auto& profile : catalog::profiles)
            {
                actors.emplace(profile.actor, &profile);
                maps[map_of(profile)].push_back(static_cast<lua_Integer>(&profile - catalog::profiles.data()) + 1);
            }
        }
    };

    const Index& catalog_index()
    {
        static const Index result;
        return result;
    }

    std::string_view text_at(lua_State* stack, int position)
    {
        size_t length{};
        const char* text = lua_tolstring(stack, position, &length);
        return {text, length};
    }

    const catalog::Profile* by_name(std::string_view name)
    {
        const auto split = name.find(' ');
        if (split == std::string_view::npos || split == 0 || name.size() > 512) return nullptr;
        const std::string_view path = name.substr(split + 1);
        const auto& actors = catalog_index().actors;
        const auto entry = actors.find(AssetString{path.begin(), path.end()});
        if (entry == actors.end()) return nullptr;
        const std::string_view family = name.substr(0, split);
        return std::ranges::equal(family, family_of(*entry->second)) ? entry->second : nullptr;
    }

    void set_text(lua_State* stack, const char* field, std::string_view value)
    {
        lua_pushlstring(stack, value.data(), value.size());
        lua_setfield(stack, -2, field);
    }

    void set_integer(lua_State* stack, const char* field, lua_Integer value)
    {
        lua_pushinteger(stack, value);
        lua_setfield(stack, -2, field);
    }

    void set_optional(lua_State* stack, const char* field, std::optional<int> value)
    {
        if (value) set_integer(stack, field, *value);
    }

    void set_flag(lua_State* stack, const char* field, bool value)
    {
        if (!value) return;
        lua_pushboolean(stack, 1);
        lua_setfield(stack, -2, field);
    }

    void set_coordinate(lua_State* stack, const char* field, double value)
    {
        const auto whole = static_cast<lua_Integer>(value);
        if (static_cast<double>(whole) == value) lua_pushinteger(stack, whole);
        else lua_pushnumber(stack, value);
        lua_setfield(stack, -2, field);
    }

    void set_door_locations(lua_State* stack, const catalog::StockPresentation& metadata)
    {
        if (metadata.door_locations.empty()) return;
        lua_createtable(stack, static_cast<int>(metadata.door_locations.size()), 0);
        lua_Integer index = 1;
        for (const auto& location : metadata.door_locations)
        {
            lua_createtable(stack, 0, 3);
            set_coordinate(stack, "X", location.x);
            set_coordinate(stack, "Y", location.y);
            set_coordinate(stack, "Z", location.z);
            lua_rawseti(stack, -2, index++);
        }
        lua_setfield(stack, -2, "door_locations");
    }

    void set_layout_fields(lua_State* stack, const catalog::StockClass& family, const catalog::StockPresentation& metadata)
    {
        set_flag(stack, "paired_doors", family.paired_doors);
        set_flag(stack, "stock_alarm", metadata.stock_alarm);
        set_optional(stack, "open_pitch", metadata.open_pitch);
        set_optional(stack, "open_roll", metadata.open_roll);
        set_optional(stack, "open_yaw", metadata.open_yaw);
        set_optional(stack, "lid_ignores_channel", metadata.lid_ignores_channel);
        set_door_locations(stack, metadata);
        if (family.spawner_names.empty()) return;
        lua_createtable(stack, static_cast<int>(family.spawner_names.size()), 0);
        lua_Integer index = 1;
        for (const auto* name : family.spawner_names)
        {
            const auto text = RC::to_utf8_string(name);
            lua_pushlstring(stack, text.data(), text.size());
            lua_rawseti(stack, -2, index++);
        }
        lua_setfield(stack, -2, "spawner_names");
    }

    void set_family_fields(lua_State* stack, const catalog::StockClass& family, const catalog::StockPresentation& metadata)
    {
        set_text(stack, "actor_class", RC::to_utf8_string(family.actor_class));
        set_integer(stack, "capacity", family.slots);
        set_flag(stack, "lockable", family.pry_entry != 0);
        set_flag(stack, "key_unlock_only", family.key_unlock_only);
        set_flag(stack, "armor_first", family.armor_first);
        set_flag(stack, "deferred_pry", family.pry_start_entry != 0);
        set_flag(stack, "electronic", metadata.electronic);
        set_flag(stack, "power_box", metadata.power_box);
        set_flag(stack, "hinge_arrow", metadata.hinge_arrow);
        set_layout_fields(stack, family, metadata);
        if (family.paired_doors || !metadata.random_lid) return;
        const auto& random = *metadata.random_lid;
        lua_createtable(stack, 3, 0);
        lua_pushstring(stack, random.axis);
        lua_rawseti(stack, -2, 1);
        lua_pushinteger(stack, random.low);
        lua_rawseti(stack, -2, 2);
        lua_pushinteger(stack, random.high);
        lua_rawseti(stack, -2, 3);
        lua_setfield(stack, -2, "random_lid");
    }

    void push_profile(lua_State* stack, const catalog::Profile& profile, std::string_view map)
    {
        const auto path = RC::to_utf8_string(profile.actor);
        auto name = RC::to_utf8_string(family_of(profile));
        name.append(" ").append(path);
        const bool base = profile.stock_class == &catalog::small_crate;
        lua_createtable(stack, 0, base || profile.pinned_furniture ? 8 : 16);
        set_integer(stack, "index", static_cast<lua_Integer>(&profile - catalog::profiles.data()) + 1);
        set_text(stack, "map", map);
        set_text(stack, "name", name);
        set_text(stack, "path", path);
        set_integer(stack, "salt", profile.salt);
        set_flag(stack, "guarantee_spawn", profile.guarantee_spawn);
        if (profile.replenish_override) set_integer(stack, "replenish_mode", profile.replenish_override);
        if (base) return;
        const auto* metadata = catalog::presentation_for(profile.stock_class);
        if (!metadata) return;
        if (profile.pinned_furniture)
        {
            if (metadata->pinned_field) set_flag(stack, metadata->pinned_field, true);
            set_door_locations(stack, *metadata);
        }
        else set_family_fields(stack, *profile.stock_class, *metadata);
    }

    int profile(const Lua& lua)
    {
        auto* stack = lua.get_lua_state();
        if (lua_gettop(stack) != 2 || lua_type(stack, 1) != LUA_TSTRING) return 0;
        const auto map = text_at(stack, 1);
        const catalog::Profile* match{};
        if (lua_type(stack, 2) == LUA_TSTRING) match = by_name(text_at(stack, 2));
        else if (lua_type(stack, 2) == LUA_TNUMBER)
        {
            int integral{};
            const auto value = lua_tointegerx(stack, 2, &integral);
            if (integral && value > 0 && value <= static_cast<lua_Integer>(catalog::profiles.size()))
                match = &catalog::profiles[static_cast<std::size_t>(value - 1)];
        }
        else return 0;

        if (match && std::ranges::equal(map, map_of(*match))) push_profile(stack, *match, map);
        else lua_pushnil(stack);
        lua_pushboolean(stack, match != nullptr);
        return 2;
    }

    int indices(const Lua& lua)
    {
        auto* stack = lua.get_lua_state();
        if (lua_gettop(stack) != 1 || lua_type(stack, 1) != LUA_TSTRING) return 0;
        const auto map = text_at(stack, 1);
        if (map.size() > 180)
        {
            lua_newtable(stack);
            return 1;
        }
        const auto& maps = catalog_index().maps;
        const auto entry = maps.find(AssetString{map.begin(), map.end()});
        if (entry == maps.end())
        {
            lua_newtable(stack);
            return 1;
        }
        lua_createtable(stack, static_cast<int>(entry->second.size()), 0);
        lua_Integer index = 1;
        for (const auto value : entry->second)
        {
            lua_pushinteger(stack, value);
            lua_rawseti(stack, -2, index++);
        }
        return 1;
    }

    int layout(const Lua& lua)
    {
        auto* stack = lua.get_lua_state();
        if (lua_gettop(stack) != 1 || lua_type(stack, 1) != LUA_TSTRING) return 0;
        const auto name = text_at(stack, 1);
        const auto found = std::ranges::find_if(catalog::stock_classes, [name](const auto* family) {
            return std::ranges::equal(name, AssetText{family->actor_class});
        });
        const auto* metadata = found != catalog::stock_classes.end() && *found != &catalog::small_crate
            ? catalog::presentation_for(*found) : nullptr;
        if (metadata)
        {
            lua_createtable(stack, 0, 8);
            set_layout_fields(stack, **found, *metadata);
        }
        else lua_pushnil(stack);
        return 1;
    }
}

void silverfish::loot_catalog::register_lua(Lua& lua)
{
    lua.register_function("SilverfishAuthoredLootProfile", profile);
    lua.register_function("SilverfishAuthoredLootIndices", indices);
    lua.register_function("SilverfishAuthoredLootLayout", layout);
}

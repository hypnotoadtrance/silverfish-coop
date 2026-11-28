package.path = "mod/SilverfishCoop/Scripts/?.lua;" .. package.path
package.loaded.guest_save = {}
package.preload.authored_loot_registry = function() error("the native catalog loaded legacy Lua data") end

local first = "/Game/Classes/Maps/Maps_OverWorld/Observitory_P"
local other = "/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P"
local stock = "/Game/Classes/Actors/Lootables/LootCrate_Small_BP.LootCrate_Small_BP_C"
local stock_rows, lookups, lists, discoveries = {}, 0, 0, 0
for index, map in ipairs({first, first, other}) do
    local map_leaf = map:match("([^/]+)$")
    local path = ("%s.%s:PersistentLevel.LootCrate_Small_BP_C_%d"):format(map, map_leaf, index)
    stock_rows[index] = {index = index, name = "LootCrate_Small_BP_C " .. path, map = map, path = path, salt = index}
end

function SilverfishAuthoredLootProfile(map, key)
    lookups = lookups + 1
    for index, row in ipairs(stock_rows) do
        if index == key or row.name == key then
            if row.map ~= map then return nil, true end
            local copy = {}
            for field, value in pairs(row) do copy[field] = value end
            return copy, true
        end
    end
    return nil, false
end

function SilverfishAuthoredLootIndices(map)
    lists = lists + 1
    return map == first and {1, 2} or map == other and {3} or {}
end

function SilverfishAuthoredLootLayout(class)
    assert(class == stock)
    return {open_pitch = 0, lid_ignores_channel = 0}
end

function SilverfishDiscoverNativeLootCrate(index)
    discoveries = discoveries + 1
    assert(index == 4)
    local path = first .. ".Observitory_P:PersistentLevel.LootCrate_Small_BP_C_4"
    return index, "LootCrate_Small_BP_C " .. path, stock, 4, 2, first, false, stock, false, 0
end

local loot = require("native_loot")
assert(lookups == 0 and lists == 0 and discoveries == 0)
local selected = loot.profile(first, stock_rows[2].name)
assert(selected.index == 2 and selected.capacity == 2 and selected.world == first .. ".Observitory_P")
assert(loot.profile_at(first, 2) == selected and loot.profile_at(other, 2) == nil and lookups == 1)
assert(loot.profile(first, stock_rows[3].name) == nil and discoveries == 0 and lookups == 2)
local dynamic = loot.profile_at(first, 4)
assert(dynamic and dynamic.open_pitch == 0 and dynamic.lid_ignores_channel == 0 and discoveries == 1)
local visible = loot.profiles(first)
assert(#visible == 3 and visible[1].index == 1 and visible[2] == selected and visible[3] == dynamic)
assert(loot.profiles(first) == visible and lists == 1 and lookups == 4)
assert(loot.profile_at(other, 4) == nil and discoveries == 1)
print("lazy native loot preserves exact static identity and dynamic ordering")

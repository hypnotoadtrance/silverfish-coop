local loot = {}
local guest_save = require("guest_save")
local world_path = require("world_path")
local catalog_profile = SilverfishAuthoredLootProfile
local catalog_indices = SilverfishAuthoredLootIndices
local catalog_layout = SilverfishAuthoredLootLayout
local native_catalog = type(catalog_profile) == "function" and type(catalog_indices) == "function"
    and type(catalog_layout) == "function"
if not native_catalog and os.getenv("SILVERFISH_COOP_INSTALLED_TITLE") == "1" then
    error("The installed co-op runtime is missing the native loot catalog", 0)
end
local registry = not native_catalog and require("authored_loot_registry") or nil

local crate_class = "/Game/Classes/Actors/Lootables/LootCrate_Small_BP.LootCrate_Small_BP_C"
local cabinet_class = "/Game/Classes/Actors/Lootables/LootCabnet_Small_BP.LootCabnet_Small_BP_C"
local desk_class = "/Game/Classes/Actors/Lootables/LootCabinet_Desk_BP.LootCabinet_Desk_BP_C"
local spawner_class = "/Game/Classes/Actors/Lootables/Loot_Spawner.Loot_Spawner_C"
local box_class = "/Script/Engine.BoxComponent"
local statics_path = "/Script/Engine.Default__GameplayStatics"
local code_library = "/Game/Classes/Libraries/Fuctions_Lib/FL_CodeLib01.Default__FL_CodeLib01_C"
local replenish_rule = "ReplenishLoot_5_0542042A4D8D98E206019BA9B5A3E23F"
local instance_class = "/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C"
local save_class = "/Game/Classes/Global/SaveGame_BP.SaveGame_BP_C"
local pawn_class = "/Game/Classes/Player/Player_FP.Player_FP_C"
local controller_class = "/Game/Classes/Player/PlayerControler_FP.PlayerControler_FP_C"
local item_class = "/Game/Classes/Items/Item_Master_BP.Item_Master_BP_C"
local armor_class = "/Game/Classes/Armor_Items/Item_ArmorMaster_BP.Item_ArmorMaster_BP_C"
local helmet_class = "/Game/Classes/Armor_Items/Item_HelmetMaster_BP.Item_HelmetMaster_BP_C"
local permanent_field = "PermanentEffects_42_E298D351429CF6DCAE0911A4D1EEDB00"
local item_field = "Item_Class_3_2813641E42AA35FC0693029E4EE49F81"
local guid_field = "GUID_27_E1095FFF4FE869D46C601BAD3A1A0F9A"
local max_inventory, max_effects = 4096, 256
local crate_fixture_trace_color = {R = 0, G = 0, B = 0, A = 1}
local docks_map = "/Game/Classes/Maps/Maps_OverWorld/Docks_01_P"

local maps, names, authored, discovered, layouts = {}, {}, {}, {}, {}
local layout_fields = {"paired_doors", "spawner_names", "stock_alarm", "open_pitch", "open_roll", "open_yaw",
    "lid_ignores_channel", "door_locations"}
local function intern(profile)
    authored[profile.index], names[profile.name] = profile, profile
    profile.world = profile.path:match("^(.-):PersistentLevel%.")
    profile.capacity = profile.capacity or ((profile.small_cabinet or profile.office_desk) and 4 or 2)
    return profile
end

if registry then
    for _, profile in ipairs(registry) do
        intern(profile)
        maps[profile.map] = maps[profile.map] or {}
        table.insert(maps[profile.map], profile)
        if profile.actor_class and not layouts[profile.actor_class] then
            layouts[profile.actor_class] = {}
            for _, name in ipairs(layout_fields) do layouts[profile.actor_class][name] = profile[name] end
        end
    end
end

local function authored_at(map, index)
    local profile = authored[index]
    if profile then return profile.map == map and profile or nil, true end
    if not native_catalog or not map then return nil, false end
    local row, known = catalog_profile(map, index)
    return row and intern(row), known
end

function loot.profiles(map)
    if not map then return {} end
    local profiles = maps[map]
    if profiles then return profiles end
    profiles = {}
    if native_catalog then
        for _, index in ipairs(catalog_indices(map) or {}) do
            local profile = authored_at(map, index)
            if profile then table.insert(profiles, profile) end
        end
    end
    maps[map] = profiles
    return profiles
end

local function discover(map, target)
    if type(SilverfishDiscoverNativeLootCrate) ~= "function" then return end
    local index, full_name, stock_class, salt, capacity, owner, streamed, class, guaranteed, runtime_id =
        SilverfishDiscoverNativeLootCrate(target)
    if not index or owner ~= map then return end
    local family, path = full_name:match("^(%S+) (%S+)$")
    local leaf = world_path.leaf(map)
    if not leaf or not world_path.level_actor_package(path) then return end
    local source = streamed and (map .. "|" .. path) or path
    local stock_family = stock_class:match("%.([^%.]+)$")
    if not family or not stock_family then return end
    local name
    if runtime_id and runtime_id > 0 then
        name = ("%s %s runtime:%s:%d"):format(stock_family, class, map, runtime_id)
    else
        name = class == stock_class and (family .. " " .. source) or (stock_family .. " " .. class .. " " .. source)
    end
    local previous = names[name]
    if previous and previous.index == index then return previous end
    local profile = {index = index, name = name, full_name = full_name, path = path, world = map .. "." .. leaf, map = map,
        actor_class = class, salt = salt, capacity = capacity, discovered = true, streamed = streamed,
        guarantee_spawn = guaranteed}
    local layout = layouts[stock_class]
    if not layout and native_catalog then
        layout = catalog_layout(stock_class) or {}
        layouts[stock_class] = layout
    end
    for key, value in pairs(layout or {}) do profile[key] = value end
    local profiles = loot.profiles(map)
    if previous then
        discovered[previous.index] = nil
        for position, row in ipairs(profiles) do
            if row == previous then profiles[position] = profile break end
        end
    else
        table.insert(profiles, profile)
    end
    discovered[index], names[name] = profile, profile
    return profile
end

function loot.profile_at(map, index)
    local profile, known = authored_at(map, index)
    if known then return profile end
    local dynamic = discovered[index] or discover(map, index)
    return dynamic and dynamic.map == map and dynamic or nil
end

function loot.profile(map, name)
    local profile = name == nil and loot.profiles(map)[1] or names[name]
    if not profile and type(name) == "string" and map then
        if native_catalog then
            local row, known = catalog_profile(map, name)
            if known then return row and intern(row) end
        end
        local source = name:match("^%S+ %S+ (%S+)$") or name:match("^%S+ (%S+)$")
        local parent, path = (source or ""):match("^([^|]+)|([^|]+)$")
        if parent == map and world_path.level_actor_package(path) then
            profile = discover(map, path)
        elseif world_path.actor_package(source) == map then
            profile = discover(map, source)
        end
        if profile and profile.name ~= name then return nil end
    end
    return profile and profile.map == map and profile or nil
end

function loot.supports_outcome(profile)
    return profile and not profile.lockable and not profile.random_lid and not profile.electronic
end

local function valid(value)
    return value ~= nil and value ~= false and value:IsValid()
end

local function same(first, second)
    return valid(first) and valid(second) and first:GetAddress() == second:GetAddress()
end

local function exact(value, class)
    return valid(value) and same(value:GetClass(), class) and not value:GetFullName():find("Default__", 1, true)
end

local function authority(actor, world)
    return valid(actor) and same(actor:GetWorld(), world) and actor:HasAuthority() and not actor:IsActorBeingDestroyed()
end

function loot.matches_crate(actor, world, profile)
    if not valid(actor) or actor:IsActorBeingDestroyed() or actor:GetFullName() ~= (profile.full_name or profile.name) then
        return false
    end
    if profile.streamed then return world_path.visible_actor_level(actor, world) ~= nil end
    return same(actor:GetWorld(), world)
end

function loot.temporary_activation(crate, pawn)
    if not valid(crate) or crate.Replenish_Mode ~= 1 or not valid(pawn)
        or not pawn:HasAuthority() or not (same(crate:GetWorld(), pawn:GetWorld())
            or world_path.visible_actor_level(crate, pawn:GetWorld())) then return end
    local instance = crate["As Game Instance FP"]
    local save = exact(instance, StaticFindObject(instance_class)) and instance.SaveSlot_Ref
    if not exact(save, StaticFindObject(save_class)) or not same(pawn.Save, save) or not save.GameRules
        or save.GameRules[replenish_rule] ~= true then return end
    local library = StaticFindObject(code_library)
    if not valid(library) then return end
    local result = {}
    library:Find_ActorOnTempActivations(crate, crate, result)
    if type(result.Found) == "boolean" then return result.Found, save, library end
end

local function finite(value)
    return type(value) == "number" and value == value and math.abs(value) < math.huge
end

local function lucky_name(value)
    if value ~= nil and type(value) ~= "string" then value = value:ToString() end
    return type(value) == "string" and value:lower() == "luckylooter"
end

local function array_size(array, maximum)
    local count = array and math.tointeger(array:GetArrayNum())
    if not count or count < 0 or count > maximum then
        error("native_loot_trait_array_unavailable", 0)
    end
    return count
end

local function with_luck(array)
    for index = 1, array_size(array, max_effects) do
        if lucky_name(array[index]) then return true end
    end
    return false
end

local function valid_guid(guid)
    if not guid then return false end
    local a, b, c, d = math.tointeger(guid.A), math.tointeger(guid.B), math.tointeger(guid.C), math.tointeger(guid.D)
    return a ~= nil and b ~= nil and c ~= nil and d ~= nil and (a ~= 0 or b ~= 0 or c ~= 0 or d ~= 0)
end

local function item_defaults(row, base, require_guid)
    local class = row and row[item_field]
    if not valid(class) or (require_guid and not valid_guid(row[guid_field])) then return nil end
    local cdo = class:GetCDO()
    if not valid(cdo) or not same(cdo:GetClass(), class) then
        error("native_loot_item_defaults_unavailable", 0)
    end
    if cdo:IsA(base) then return cdo end
end

local function item_luck(items, base, backpack)
    for index = 1, array_size(items, max_inventory) do
        local defaults = item_defaults(items[index], base, not backpack)
        if defaults then
            local contributes = not backpack
            if backpack then
                local kind, forced = defaults.ItemType, defaults.ForcePassives_InBackPack
                if type(kind) ~= "number" or not math.tointeger(kind) or kind < 0 or kind > 255
                    or type(forced) ~= "boolean" then error("native_loot_backpack_passive_gate_unavailable", 0) end
                contributes = kind == 0 or forced
            end
            if contributes and with_luck(defaults.PassiveEffects) then return true end
        end
    end
    return false
end

function loot.lucky_looter(save)
    if not exact(save, StaticFindObject(save_class)) then error("native_loot_trait_save_unavailable", 0) end
    local temporary = save.PlayerTempEffects
    if not temporary or #temporary > max_effects then error("native_loot_temp_effects_unavailable", 0) end
    local temporary_luck = false
    temporary:ForEach(function(key)
        if lucky_name(key:get()) then
            temporary_luck = true
            return true
        end
    end)
    if temporary_luck then return true, "temporary" end
    if save.Character and with_luck(save.Character[permanent_field]) then return true, "permanent" end
    if not save.Character then error("native_loot_character_traits_unavailable", 0) end

    -- Stock Compile_PassiveEffects reads class defaults with the backpack
    -- activation gates above and accepts GUID-valid equipped gear.
    local item = StaticFindObject(item_class)
    local armor = StaticFindObject(armor_class)
    local helmet = StaticFindObject(helmet_class)
    if not valid(item) or not valid(armor) or not valid(helmet) then
        error("native_loot_item_classes_unavailable", 0)
    end
    if item_luck(save.PlayerBackpack, item, true) then return true, "backpack" end
    local worn_armor = item_defaults(save.PlayerArmor, armor, true)
    if worn_armor and with_luck(worn_armor.PassiveEffects) then return true, "armor" end
    local worn_helmet = item_defaults(save.PlayerHelmet, helmet, true)
    if worn_helmet and with_luck(worn_helmet.PassiveEffects) then return true, "helmet" end
    if item_luck(save.PlayerEquipment, item, false) then return true, "equipment" end
    return false, "none"
end

local function host_context(state, phase, profile)
    local world = state.world
    local host = state.local_pawn and state.local_pawn.pawn
    local controller = state.local_pawn and state.local_pawn.controller_object
    if phase ~= "hosting" or not profile or state.map ~= profile.map or not state.listening or state.server
        or not valid(world) or world:GetFullName() ~= "World " .. profile.world
        or not exact(host, StaticFindObject(pawn_class)) or not authority(host, world)
        or not exact(controller, StaticFindObject(controller_class)) or not authority(controller, world)
        or not controller:IsLocalController() or not same(controller.Pawn, host)
        or not same(host.Controller, controller) then
        error("native_loot_authority_unavailable", 0)
    end
    local statics = StaticFindObject(statics_path)
    local instance = valid(statics) and statics:GetGameInstance(host)
    local stock = valid(instance) and instance.SaveSlot_Ref
    if not exact(instance, StaticFindObject(instance_class)) or not exact(stock, StaticFindObject(save_class))
        or not same(host.Save, stock) then error("native_loot_canonical_save_unavailable", 0) end
    return host, world, instance, stock
end

local function participant(state, name, host, world)
    local match
    local class = StaticFindObject(pawn_class)
    for _, details in ipairs(state.pawns) do
        local pawn = details.pawn
        if details.name == name and exact(pawn, class) and authority(pawn, world) and pawn:GetFullName() == name
            and (same(pawn, host) or (details.kind == "guest" and guest_save.matches(pawn))) then
            if match then error("native_loot_opener_ambiguous", 0) end
            match = pawn
        end
    end
    if not match or match.Dead ~= false or not finite(match.Save.PlayerHealth) or match.Save.PlayerHealth <= 0 then
        error("native_loot_standing_opener_unavailable", 0)
    end
    return match
end

local function find_crate(world, profile)
    local class = StaticFindObject(profile.actor_class
        or profile.office_desk and desk_class or profile.small_cabinet and cabinet_class or crate_class)
    local crate = StaticFindObject(profile.path)
    if not exact(crate, class) or not loot.matches_crate(crate, world, profile) or not crate:HasAuthority()
        or crate.SpawnSalt ~= profile.salt then
        error("native_loot_authored_crate_unavailable", 0)
    end
    return crate
end

local function child_spawners(crate, instance, profile)
    local class = StaticFindObject(spawner_class)
    local spawners = {}
    for index = 1, profile.capacity do
        local field = profile.spawner_names and profile.spawner_names[index]
            or (index == 1 and "Loot_Spawner" or "Loot_Spawner" .. (index - 1))
        local child = crate[field]
        if not exact(child, class) or not same(child:GetOwner(), crate) or not same(child.Container, crate)
            or not same(child["As Game Instance FP"], instance) then
            error("native_loot_exact_crate_spawners_unavailable", 0)
        end
        for previous = 1, index - 1 do
            if same(spawners[previous], child) then error("native_loot_crate_spawners_ambiguous", 0) end
        end
        spawners[index] = child
    end
    return spawners
end

local function distance_to_box(pawn, box, allow_distant)
    local position, target = pawn:K2_GetActorLocation(), box:K2_GetComponentLocation()
    local x, y, z = position.X - target.X, position.Y - target.Y, position.Z - target.Z
    local extent = box:GetScaledBoxExtent()
    local squared = 0
    for _, dimension in ipairs({
        { box:GetForwardVector(), extent.X },
        { box:GetRightVector(), extent.Y },
        { box:GetUpVector(), extent.Z },
    }) do
        local direction, radius = dimension[1], dimension[2]
        local dot = x * direction.X + y * direction.Y + z * direction.Z
        if not finite(dot) or not finite(radius) or radius < 0 then error("native_loot_invalid_crate_box", 0) end
        local offset = math.max(0, math.abs(dot) - radius)
        squared = squared + offset * offset
    end
    if not finite(squared) then error("native_loot_invalid_crate_box", 0) end
    if not allow_distant then
        local range = pawn.InteractionRange
        if not finite(range) or range <= 0 or range > 1000 or squared > range * range then
            error("native_loot_crate_out_of_reach", 0)
        end
    end
    return target, math.sqrt(squared)
end

function loot.qualify(state, phase, pawn_name, requested_crate, allow_distant)
    local profile = loot.profile(state.map, requested_crate)
    if type(pawn_name) ~= "string" or not profile then
        error("native_loot_expected_exact_pawn_and_crate", 0)
    end
    local host, world, instance, stock = host_context(state, phase, profile)
    local pawn = participant(state, pawn_name, host, world)
    local crate = find_crate(world, profile)
    local box = crate.Box
    if crate.Looted ~= false or crate.SpawnedValue ~= 0 or crate.GuaranteeSpawn ~= (profile.guarantee_spawn == true)
        or crate.IgnoreKarma ~= (profile.armor_first == true) or profile.replenish_mode and crate.Replenish_Mode ~= profile.replenish_mode
        or not same(crate["As Game Instance FP"], instance) or not exact(box, StaticFindObject(box_class))
        or not same(box:GetOwner(), crate) then error("native_loot_crate_not_ready", 0) end
    local collision = box:GetCollisionEnabled()
    if collision ~= 1 and collision ~= 3 then error("native_loot_crate_box_not_interactable", 0) end
    local position, distance = distance_to_box(pawn, box, allow_distant)
    local spawners = child_spawners(crate, instance, profile)
    local trait, source = loot.lucky_looter(pawn.Save)
    return { world = world, instance = instance, stock = stock, pawn = pawn, save = pawn.Save, crate = crate, profile = profile,
        box = box, spawners = spawners, lucky_looter = trait, lucky_source = source,
        position = position, distance = distance }
end

local function crate_fixture_floor(state, phase, scope, pawn_name, requested_crate, rotation)
    local pawn, box, point = scope.pawn, scope.box, scope.position
    local trace = StaticFindObject("/Script/Engine.Default__KismetSystemLibrary")
    local capsule, camera = pawn.CapsuleComponent, pawn.Camera
    local origin, box_extent = pawn:K2_GetActorLocation(), box:GetScaledBoxExtent()
    if not valid(trace) or not valid(capsule) or not same(capsule:GetOwner(), pawn) or not valid(camera)
        or not same(camera:GetOwner(), pawn) or not origin or not box_extent or not finite(box_extent.Z) or box_extent.Z <= 0 then
        error("native_loot_crate_fixture_floor_scope_unavailable", 0)
    end
    local half_height = capsule:GetScaledCapsuleHalfHeight()
    if not finite(half_height) or half_height < 20 or half_height > 150 then
        error("native_loot_crate_fixture_capsule_unavailable", 0)
    end
    local ignore = {scope.crate}
    for _, detail in ipairs(state.pawns) do
        if valid(detail.pawn) then ignore[#ignore + 1] = detail.pawn end
    end
    local forward = box:GetForwardVector()
    local bearing = forward and finite(forward.X) and finite(forward.Y) and math.atan(forward.Y, forward.X) or 0
    local moved = false
    for _, distance in ipairs({125, 155, 195, 225}) do
        for _, turn in ipairs({0, 45, -45, 90, -90, 135, -135, 180}) do
            local angle = bearing + math.rad(turn)
            local x, y = point.X + distance * math.cos(angle), point.Y + distance * math.sin(angle)
            local top, bottom = point.Z + 135, point.Z - 235
            local hit = {}
            local found = trace:LineTraceSingle(pawn, {X = x, Y = y, Z = top}, {X = x, Y = y, Z = bottom},
                0, false, ignore, 0, hit, true, crate_fixture_trace_color, crate_fixture_trace_color, 0)
            hit = hit.OutHit or hit
            local floor, normal = hit.ImpactPoint, hit.ImpactNormal
            if found == true and floor and normal and finite(floor.Z) and finite(normal.Z) and normal.Z >= 0.7
                and floor.Z >= bottom and floor.Z < top - 1 then
                local at = {X = x, Y = y, Z = floor.Z + half_height + 2}
                if pawn:K2_TeleportTo(at, rotation) then
                    moved = true
                    local actual, eye = pawn:K2_GetActorLocation(), camera:K2_GetComponentLocation()
                    if actual and eye and finite(eye.Z) and eye.Z > point.Z + box_extent.Z + 12
                        and (actual.X - at.X)^2 + (actual.Y - at.Y)^2 + (actual.Z - at.Z)^2 <= 18^2 then
                        local checked, current = pcall(loot.qualify, state, phase, pawn_name, requested_crate)
                        if checked then
                            pawn:ForceNetUpdate()
                            return current
                        end
                    end
                end
            end
        end
    end
    if moved and not pawn:K2_TeleportTo(origin, rotation) then error("mutation_unverified_native_loot_crate_fixture_floor_rollback", 0) end
    if moved then pawn:ForceNetUpdate() end
    error("native_loot_crate_fixture_no_floor_above_focus_plane", 0)
end

function loot.approach_fixture(state, phase, pawn_name, requested_crate)
    local scope = loot.qualify(state, phase, pawn_name, requested_crate, true)
    local pawn, point = scope.pawn, scope.position
    local rotation = pawn:K2_GetActorRotation()
    if scope.profile.paired_doors or scope.profile.lockable or scope.profile.capacity >= 4
        or scope.profile.guarantee_spawn and scope.profile.map == docks_map then
        local input = require("native_authored_pickup_input_fixture")
        input.approach_exact_container(state, phase, scope.profile, pawn, scope.crate, scope.box)
        return loot.qualify(state, phase, pawn_name, requested_crate)
    end
    if scope.profile.index > 3 then return crate_fixture_floor(state, phase, scope, pawn_name, requested_crate, rotation) end
    for _, distance in ipairs({ 180, 240, 130 }) do
        for _, offset in ipairs({ { distance, 0 }, { -distance, 0 }, { 0, distance }, { 0, -distance } }) do
            for _, height in ipairs({ 50, 100, 0 }) do
                if pawn:K2_TeleportTo({ X = point.X + offset[1], Y = point.Y + offset[2], Z = point.Z + height }, rotation) then
                    pawn:ForceNetUpdate()
                    return loot.qualify(state, phase, pawn_name, requested_crate)
                end
            end
        end
    end
    error("native_loot_crate_has_no_qualified_fixture_position", 0)
end

function loot.claim_context(state, phase, pawn_name, requested_crate, point)
    local profile = requested_crate and loot.profile(state.map, requested_crate)
    if not profile then error("native_loot_expected_exact_crate", 0) end
    local host, world, _, stock = host_context(state, phase, profile)
    local pawn = participant(state, pawn_name, host, world)
    local crate = find_crate(world, profile)
    if crate.Looted ~= true then error("native_loot_crate_not_open", 0) end
    local target, from = point or crate:K2_GetActorLocation(), pawn:K2_GetActorLocation()
    if not target or not from or not finite(target.X) or not finite(target.Y) or not finite(target.Z) then
        error("native_loot_item_position_invalid", 0)
    end
    local dx, dy, dz = target.X - from.X, target.Y - from.Y, target.Z - from.Z
    local range = pawn.InteractionRange
    local distance = math.sqrt(dx * dx + dy * dy + dz * dz)
    if not finite(range) or range <= 0 or range > 1000 or not finite(distance)
        or distance > (point and math.min(range, 250) or range) then
        error("native_loot_crate_out_of_reach", 0)
    end
    return { world = world, pawn = pawn, save = pawn.Save, stock = stock, distance = distance, crate = crate, profile = profile }
end

local function daily_replenishment(state, world, instance, save, library, active)
    local day_profile = require("authored_world_view")[state.map]
    local day_path = day_profile and day_profile.day:match("^%S+ (/Game/%S+)$")
    local day = day_path and StaticFindObject(day_path)
    local day_class = StaticFindObject("/Game/Classes/Actors/DayCycle_SunControler_BP.DayCycle_SunControler_BP_C")
    if active() ~= true or not exact(day, day_class)
        or not authority(day, world) or not same(day["Game Instance"], instance) then
        error("native_loot_temporary_activation_fixture_unavailable", 0)
    end
    local function fill_minimum()
        for _, other in ipairs(loot.profiles(state.map)) do
            if save.TempActivations:GetArrayNum() >= 3 then return end
            local actor = StaticFindObject(other.path)
            if authority(actor, world) and actor:GetFullName() == other.name and actor.Replenish_Mode == 1 then
                library:AddActor_ToTempActivations(actor, actor, {})
            end
        end
        if save.TempActivations:GetArrayNum() < 3 then error("native_loot_replenishment_fixture_too_few_activations", 0) end
    end
    for days = 1, 12 do
        fill_minimum()
        local before = save.TempActivations:GetArrayNum()
        day:Daily_Update()
        if not same(instance.SaveSlot_Ref, save) or save.TempActivations:GetArrayNum() >= before then
            error("native_loot_replenishment_fixture_daily_update_unverified", 0)
        end
        if active() == false then
            return days
        end
    end
    error("native_loot_replenishment_fixture_activation_still_present", 0)
end

function loot.replenish_fixture(state, phase, requested_crate)
    local profile = loot.profile(state.map, requested_crate)
    local host, world, instance = host_context(state, phase, profile)
    local crate = find_crate(world, profile)
    local active, save, library = loot.temporary_activation(crate, host)
    if active ~= true or crate.Looted ~= true then error("native_loot_temporary_activation_fixture_unavailable", 0) end
    return daily_replenishment(state, world, instance, save, library, function()
        if crate.Looted == true then return loot.temporary_activation(crate, host) end
    end)
end

function loot.expire_loose_fixture(state, phase, path)
    local area = type(path) == "string" and path:match("^(/Game/Classes/Maps/[%w_/]+)%.[%w_]+:PersistentLevel%.[%w_]+$")
    local actor = area and path:match(":PersistentLevel%.([%w_]+)$")
    if not actor or os.getenv("SILVERFISH_COOP_NATIVE_FIXTURES") ~= "1"
        or os.getenv("SILVERFISH_COOP_HEADLESS") ~= "1" then error("native_loot_temporary_source_unavailable", 0) end
    local id = actor .. "-" .. area:match("([^/]+)$") .. "-"
    local profile = loot.profile(state.map)
    local _, world, instance, save = host_context(state, phase, profile)
    local library = StaticFindObject(code_library)
    if not valid(library) or not save.GameRules or save.GameRules[replenish_rule] ~= true then
        error("native_loot_temporary_activation_fixture_unavailable", 0)
    end
    local function active()
        local entries = save.TempActivations
        local count = entries and math.tointeger(entries:GetArrayNum())
        if not count or count < 0 or count > 16384 then return end
        for index = 1, count do
            local value = entries[index]
            if type(value) == "userdata" then value = value:ToString() end
            if type(value) ~= "string" then return end
            if value == id then return true end
        end
        return false
    end
    return daily_replenishment(state, world, instance, save, library, active)
end

-- Each address comes from an exact owned child's stock SpawnLoot out parameter.
function loot.results(scope, outputs)
    local receipt = SilverfishDescribeNativeLootRoll(scope.crate:GetAddress(), table.unpack(outputs))
    if type(receipt) ~= "table" then error("native_loot_result_scope_unavailable", 0) end

    local items = {}
    for slot, address in ipairs(outputs) do
        if address > 0 then
            local item = receipt[slot]
            local path = item and item.actor:match("^%S+ (.+)$")
            local actor = path and StaticFindObject(path)
            if not authority(actor, scope.world) or actor:GetAddress() ~= address then
                error("native_loot_result_item_unavailable", 0)
            end
            item.object = actor
            items[#items + 1] = item
        end
    end
    return items
end

return loot

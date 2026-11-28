-- Separately staged headless fixture. The SilverfishCoop Lua module stays disabled.
local mailbox = os.getenv("SILVERFISH_COOP_BRIDGE")
if not mailbox or os.getenv("SILVERFISH_COOP_HEADLESS") ~= "1"
    or os.getenv("SILVERFISH_COOP_TITLE_FIXTURES") ~= "1"
    or os.getenv("SILVERFISH_COOP_NATIVE_GUEST_STATUS") ~= "1"
    or os.getenv("SILVERFISH_COOP_NATIVE_GUEST_RELOAD_FIXTURES") ~= "1" then return end

local function normalize(path)
    return (path:gsub("\\", "/"):gsub("/+$", ""):lower())
end

local title, case, bridge_id = normalize(mailbox):match(
    "^(.+/proof/ordinary%-guest%-(%x+)/guest/ordinary%-guest%-cold/titles/local)/run/game%-bridge/(%x+)$")
if not title or #case ~= 8 or #bridge_id ~= 32 then return end

local prefix = mailbox .. "/native-guest-reload-seed-"
local observatory = "World /Game/Classes/Maps/Maps_OverWorld/Observitory_P.Observitory_P"
local pistol_path = "/Game/Classes/Weapons/Wep_RustyPistol.Wep_RustyPistol_C"
local reserve_path = "/Game/Classes/Items/Ammo_Pistol_BP.Ammo_Pistol_BP_C"
local pawn_path = "/Game/Classes/Player/Player_FP.Player_FP_C"
local controller_path = "/Game/Classes/Player/PlayerControler_FP.PlayerControler_FP_C"
local instance_path = "/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C"
local save_path = "/Game/Classes/Global/SaveGame_BP.SaveGame_BP_C"
local factory_path = "/Game/Classes/Libraries/Fuctions_Lib/FL_Inventory.Default__FL_Inventory_C"
local item_class = "Item_Class_3_2813641E42AA35FC0693029E4EE49F81"
local item_guid = "GUID_27_E1095FFF4FE869D46C601BAD3A1A0F9A"
local item_ammo = "Ammo_6_4B455DAC4579E0B5AA2B1794FFE3E788"
local item_payload = "DataStruct_30_7A0DD7674F2FE505BF65209B6B2BCA59"
local zero = string.rep("0", 32)
local seeded, pending, last

local function valid(object) return object and object:IsValid() end
local function same(a, b) return valid(a) and valid(b) and a:GetAddress() == b:GetAddress() end
local function text(value) return type(value) == "userdata" and value:ToString() or value end
local function exact(object, path) return valid(object) and same(object:GetClass(), StaticFindObject(path)) end

local function asset(path)
    local object = StaticFindObject(path)
    if not valid(object) then
        LoadAsset(path)
        object = StaticFindObject(path)
    end
    assert(valid(object), "stock asset unavailable")
    return object
end

local function guid(row)
    local id = row[item_guid]
    return ("%08X%08X%08X%08X"):format(id.A & 0xffffffff, id.B & 0xffffffff, id.C & 0xffffffff, id.D & 0xffffffff)
end

local function guid_parts(id)
    return {A = tonumber(id:sub(1, 8), 16), B = tonumber(id:sub(9, 16), 16),
        C = tonumber(id:sub(17, 24), 16), D = tonumber(id:sub(25, 32), 16)}
end

local function context()
    local system = assert(StaticFindObject("/Script/Engine.Default__KismetSystemLibrary"))
    assert(normalize(text(system:GetProjectSavedDirectory())) == title .. "/game-user/saved",
        "unexpected saved directory")
    local viewport = FindFirstOf("GameViewportClient")
    local world = valid(viewport) and viewport.World
    assert(valid(world) and world:GetFullName() == observatory, "expected the isolated Observatory")
    local driver = world.NetDriver
    assert(valid(driver) and same(driver.World, world) and valid(driver.ServerConnection)
        and same(driver.ServerConnection.Driver, driver), "expected a live client connection")
    local statics = StaticFindObject("/Script/Engine.Default__GameplayStatics")
    local pawn = statics:GetPlayerPawn(world, 0)
    local controller = statics:GetPlayerController(world, 0)
    assert(exact(pawn, pawn_path) and pawn:GetLocalRole() == 2 and pawn:IsLocallyControlled()
        and not pawn:HasAuthority() and not pawn:IsActorBeingDestroyed() and pawn.Dead == false
        and same(pawn:GetWorld(), world) and exact(controller, controller_path)
        and same(controller.Pawn, pawn) and same(pawn.Controller, controller) and controller.Loading == false,
        "expected the live stock autonomous pawn")
    local instance = world.OwningGameInstance
    local save = pawn.Save
    local scope = valid(instance) and text(instance.CurrentSaveSlot):match("^SFCoopGuest_(%x+)$")
    assert(exact(instance, instance_path) and same(viewport.GameInstance, instance) and exact(save, save_path)
        and same(instance.SaveSlot_Ref, save) and instance.SaveAfterTransition == false
        and scope and #scope == 32 and scope ~= zero and valid(save:GetOuter())
        and save:GetOuter():GetFullName() == "Package /Engine/Transient", "expected the private guest save view")
    return pawn, instance, save, scope, driver.ServerConnection
end

local function same_visit(pawn, save, scope, connection)
    return seeded and seeded.pawn == pawn:GetAddress() and seeded.pawn_name == pawn:GetFullName()
        and seeded.save == save:GetAddress() and seeded.scope == scope
        and seeded.connection == connection:GetAddress()
end

local function current()
    local pawn, instance, save, scope, connection = context()
    if not same_visit(pawn, save, scope, connection) then
        seeded = nil
        error("temporary item belongs to another guest visit", 0)
    end
    return pawn, instance, save
end

local function seed(id, wanted_scope, weapon, reserve)
    local pawn, _, save, scope, connection = context()
    assert(not wanted_scope or scope == wanted_scope, "expected the requested private guest scope")
    if not same_visit(pawn, save, scope, connection) then seeded = nil end
    assert(not seeded, "clear the existing fixture item first")
    assert(not valid(pawn.EquipedItem), "expected an empty hand before seeding")
    seeded = {pawn = pawn:GetAddress(), pawn_name = pawn:GetFullName(), save = save:GetAddress(),
        scope = scope, connection = connection:GetAddress(), original_index = save.PlayerEquipIndex,
        wanted_guid = weapon, wanted_reserve = reserve}
    pending = {id = id, action = "seed", ticks = 0}
end

local function fixture_slot(save)
    if not seeded.guid then return end
    local slots = save.PlayerEquipment
    local found
    for index = 1, slots:GetArrayNum() do
        local row = slots[index]
        if valid(row[item_class]) and guid(row) == seeded.guid then
            assert(not found and same(row[item_class], StaticFindObject(pistol_path)),
                "fixture GUID no longer identifies a unique stock pistol")
            found = index
        end
    end
    if found then return slots[found], found end
end

local function fixture_reserve(save)
    if not seeded.reserve then return end
    local backpack = save.PlayerBackpack
    local found
    for index = 1, backpack:GetArrayNum() do
        local row = backpack[index]
        if valid(row[item_class]) and guid(row) == seeded.reserve then
            assert(not found and same(row[item_class], StaticFindObject(reserve_path)),
                "fixture GUID no longer identifies a unique stock ammo stack")
            found = index
        end
    end
    if found then return backpack[found] end
end

local function owns_fixture_pistol(pawn, save, row, index, held)
    return row and valid(held) and save.PlayerEquipIndex == index - 1 and same(held:GetClass(), row[item_class])
        and same(held:GetWorld(), pawn:GetWorld()) and held:HasAuthority() and same(held:GetOwner(), pawn)
        and same(held.Instigator, pawn) and same(held.User, pawn) and held.HeldByPlayer == true
end

local function seed_reserve(pawn, instance, save)
    local class = asset(reserve_path)
    local backpack = save.PlayerBackpack
    local count = backpack:GetArrayNum()
    assert(count < 64, "unexpected fixture backpack size")
    for index = 1, count do
        assert(not same(backpack[index][item_class], class), "already carrying stock 9mm Ball")
    end
    local world, position = pawn:GetWorld(), pawn:K2_GetActorLocation()
    local ammo = world:SpawnActor(class, {X = position.X, Y = position.Y, Z = position.Z + 30},
        {Pitch = 0, Yaw = 0, Roll = 0})
    assert(valid(ammo) and same(ammo:GetClass(), class) and same(ammo:GetWorld(), world)
        and ammo:HasAuthority() and ammo.Ammo == 9, "stock ammo fixture actor did not qualify")
    local ok, reason = pcall(function()
        ammo:SetActorEnableCollision(false)
        instance:AddItemToInventory(ammo, false)
    end)
    if valid(ammo) then ammo:K2_DestroyActor() end
    assert(ok, reason)
    backpack = save.PlayerBackpack
    local row = backpack:GetArrayNum() == count + 1 and backpack[count + 1]
    assert(row and same(row[item_class], class) and row[item_ammo] == 9,
        "stock inventory did not add the expected reserve stack")
    seeded.reserve = guid(row)
    row[item_guid] = guid_parts(seeded.wanted_reserve)
    seeded.reserve = seeded.wanted_reserve
    assert(fixture_reserve(save), "local stock reserve GUID did not match the canonical ammo")
end

local function equip_stock(pawn, instance, save)
    local class, slots = asset(pistol_path), save.PlayerEquipment
    local count = slots:GetArrayNum()
    assert(count >= 8 and count <= 64, "unexpected equipment slots")
    for index = 1, count do
        assert(not same(slots[index][item_class], class), "already carrying the stock pistol")
    end
    local out, result = {}, {}
    asset(factory_path):MakeDefaultItem(class, pawn, out)
    local row = out.Item or out
    assert(same(row[item_class], class), "stock item constructor returned the wrong class")
    local stock_payload
    if seeded.wanted_guid then
        local defaults = class:GetCDO()
        assert(valid(defaults) and type(defaults.DataStruct) == "userdata",
            "the stock pistol has no readable typed payload")
        stock_payload = defaults.DataStruct
        row[item_guid] = guid_parts(seeded.wanted_guid)
        row[item_payload] = stock_payload
    end
    local identity = guid(row)
    assert(identity ~= zero, "stock item constructor returned an empty GUID")
    local rounds = seeded.wanted_guid and 7 or 0
    row[item_ammo] = rounds
    seeded.guid = identity
    instance:EquipItemToLoadout(row, result)
    local saved, index = fixture_slot(save)
    seeded.index = index
    assert(result.EquippedSuccessfully == true or result[1] == true,
        "stock loadout refused the pistol")
    assert(saved and index <= 8 and saved[item_ammo] == rounds, "stock loadout did not store the fixture pistol")
    if stock_payload then
        local held = pawn.EquipedItem
        assert(owns_fixture_pistol(pawn, save, saved, index, held),
            "canonical fixture payload requires the exact local stock pistol")
        -- UE4SS out tables do not retain native InstancedStruct storage on their own.
        save.PlayerEquipment[index][item_payload] = stock_payload
        held.DataStruct = stock_payload
    end
    if seeded.wanted_reserve then seed_reserve(pawn, instance, save) end
end

local function remove_stock()
    local pawn, instance, save = current()
    local row, index = fixture_slot(save)
    local held = pawn.EquipedItem
    if valid(held) then
        assert(owns_fixture_pistol(pawn, save, row, index, held),
            "refusing to clear a held actor without the exact local fixture row")
    end
    if row then instance:RemoveItemFromLoadout(row) end
    assert(not fixture_slot(save), "stock loadout did not remove the fixture GUID")
    if same(pawn.EquipedItem, held) then
        -- Stock loadout removal can leave the local first-person actor in hand.
        pawn.EquipedItem = nil
        held:K2_DestroyActor()
    end
    local reserve = fixture_reserve(save)
    if reserve then instance:RemoveItem(reserve[item_guid], 0, {}, {}) end
    assert(not fixture_reserve(save), "stock inventory did not remove the fixture reserve")
end

local function clear(id)
    remove_stock()
    pending = {id = id, action = "clear", ticks = 0}
end

local function readback(request)
    local pawn, instance, save = current()
    local held = pawn.EquipedItem
    if request.action ~= "seed" then
        if valid(held) and held:IsActorBeingDestroyed() ~= true then return end
        save.PlayerEquipIndex = seeded.original_index
        return seeded.guid or zero
    end
    if pawn:Check_CanUseEquipment() ~= true then return end
    equip_stock(pawn, instance, save)
    -- The native status observer independently confirms the exact equipped GUID.
    return seeded.guid
end

local function diagnostic()
    local pawn, _, save = current()
    local actor = pawn.EquipedItem
    return ("held=%s holder=%s current_slot=%s fixture_slot=%s guid=%s can_equip=%s blocked=%s using_item=%s reloading=%s")
        :format(valid(actor) and actor:GetFullName() or "-", valid(actor) and tostring(actor.HeldByPlayer) or "-",
            tostring(save.PlayerEquipIndex), tostring(seeded.index), seeded.guid or "-",
            tostring(pawn:Check_CanUseEquipment()), tostring(pawn.IsWeaponBlocked),
            tostring(pawn.UsingItem), tostring(pawn.Reloading))
end

local function finish(id, ok, result)
    local response = assert(io.open(prefix .. "reply.tsv", "wb"))
    response:write(id, "\t", ok and "ok" or "error", "\t", tostring(result):gsub("[\r\n\t]", " "):sub(1, 600), "\n")
    response:close()
end

local function read_stock()
    local pawn, _, save = current()
    local row, index = fixture_slot(save)
    local held, reserve = pawn.EquipedItem, fixture_reserve(save)
    assert(row and reserve and save.PlayerEquipIndex == index - 1 and valid(held)
        and same(held:GetClass(), row[item_class]) and same(held:GetWorld(), pawn:GetWorld()),
        "stock reload fixture view did not match the selected receiver and reserve")
    return ("%d,%d,%d"):format(row[item_ammo], held.Ammo, reserve[item_ammo])
end

LoopInGameThreadWithDelay(40, function()
    if pending then
        local request = pending
        request.ticks = request.ticks + 1
        local ok, result = pcall(readback, request)
        if ok and not result and request.ticks < 75 then return end
        pending = nil
        if ok and result then
            if request.action ~= "seed" then seeded = nil end
            finish(request.id, request.action ~= "rollback", request.failure or result)
            return
        end
        local failure = result or ("stock reload fixture " .. request.action .. " did not settle")
        local qualified, state = pcall(diagnostic)
        if qualified then failure = tostring(failure) .. " [" .. state .. "]" end
        if request.action == "seed" and seeded then
            local removed, reason = pcall(remove_stock)
            if removed then
                pending = {id = request.id, action = "rollback", ticks = 45, failure = failure}
                return
            end
            failure = tostring(failure) .. " [cleanup " .. tostring(reason) .. "]"
        end
        finish(request.id, false, request.failure and (request.failure .. " [cleanup " .. tostring(failure) .. "]") or failure)
        return
    end
    local file = io.open(prefix .. "command.tsv", "rb")
    if not file then return end
    local raw = file:read(192)
    file:close()
    local id, action, scope, weapon, reserve = (raw or ""):match(
        "^([a-f0-9]+)\t(canonical)\t([a-f0-9]+)\t([A-F0-9]+)\t([A-F0-9]+)\r?\n?$")
    if not id then id, action = (raw or ""):match("^([a-f0-9]+)\t([a-z]+)\r?\n?$") end
    if not id or #id ~= 32 or id == zero or id == last then return end
    if action == "canonical" then
        if not scope or #scope ~= 32 or #weapon ~= 32 or #reserve ~= 32 or weapon == reserve
            or weapon == zero or reserve == zero then return end
    elseif action ~= "seed" and action ~= "clear" and action ~= "read" then return end
    last = id
    local run = action == "seed" or action == "canonical"
    local ok, result = pcall(run and seed or action == "read" and read_stock or clear, id, scope, weapon, reserve)
    if not ok or action == "read" then finish(id, ok, result) end
end)

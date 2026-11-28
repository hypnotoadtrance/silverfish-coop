local mailbox = os.getenv("SILVERFISH_COOP_BRIDGE")
local lane = mailbox and mailbox:match("[/\\]portable%-title%-%x+[/\\]([%a]+)[/\\]titles[/\\]local[/\\]run[/\\]game%-bridge[/\\]%x+$")
if os.getenv("SILVERFISH_COOP_HEADLESS") ~= "1" or os.getenv("SILVERFISH_COOP_TITLE_FIXTURES") ~= "1"
    or (lane ~= "first" and lane ~= "second") then return end

local prefix = mailbox .. "/portable-guest-regen-traits-"
local world_name = "World /Game/Classes/Maps/Maps_OverWorld/Observitory_P.Observitory_P"
local item_class = "Item_Class_3_2813641E42AA35FC0693029E4EE49F81"
local gear = {Art_GlassHeart = "RegenBoost", Art_GreedyHand = "Hunger", Art_MotherDoll = "AttunedMadness"}
local last

local function valid(value) return value and value:IsValid() end
local function same(a, b) return valid(a) and valid(b) and a:GetAddress() == b:GetAddress() end
local function unwrap(value)
    if value and type(value.type) == "function" and value:type() == "RemoteUnrealParam" then return value:get() end
    return value
end

local function asset(path)
    local object = StaticFindObject(path)
    if not valid(object) then LoadAsset(path); object = StaticFindObject(path) end
    assert(valid(object), "stock regeneration fixture asset unavailable: " .. path)
    return object
end

local function artifacts()
    local classes = {}
    for name, effect in pairs(gear) do
        local class = asset(("/Game/Classes/Items/Artifacts/%s.%s_C"):format(name, name))
        local defaults = class:GetCDO()
        assert(valid(defaults) and same(defaults:GetClass(), class) and defaults.Stacks == false
            and (defaults.ItemType == 0 or defaults.ForcePassives_InBackPack == true),
            "stock artifact no longer grants backpack passives: " .. name)
        local found = false
        local passives = defaults.PassiveEffects
        for index = 1, passives:GetArrayNum() do
            found = found or passives[index]:ToString() == effect
        end
        assert(found, "stock artifact trait unavailable: " .. effect)
        classes[name] = class
    end
    return classes
end

local function matching_items(save, class)
    local count, pack = 0, save.PlayerBackpack
    for index = 1, pack:GetArrayNum() do
        if same(pack[index][item_class], class) then count = count + 1 end
    end
    return count
end

local function set_fatigue(save, value)
    local key = FName("Player_Fatigue")
    if save.Flags:Contains(key) then save.Flags:Find(key):Set(value) else save.Flags:Add(key, value) end
    assert(save.Flags:Find(key):get() == value, "fixture could not set the private fatigue flag")
end

local function stock_inputs(instance, pawn)
    local counts = {RegenBoost = 0, Hunger = 0, AttunedMadness = 0}
    local compiled = instance.PassiveEffects
    for index = 1, compiled:GetArrayNum() do
        local name = compiled[index]:ToString()
        if counts[name] then counts[name] = counts[name] + 1 end
    end
    local out = {}
    instance:Calc_PassiveAmp(1, out)
    assert(out.Size == 1 or out.Size == 2, "stock amplification output unavailable")
    return {pawn.Stimmed_RegenBoost, pawn.HungerStack, counts.RegenBoost,
        counts.Hunger, counts.AttunedMadness, out.Size - 1}
end

local function run(action, args)
    local viewport = FindFirstOf("GameViewportClient")
    local world = valid(viewport) and viewport.World
    local instance, driver = valid(world) and world.OwningGameInstance, valid(world) and world.NetDriver
    local pawn = valid(world) and asset("/Script/Engine.Default__GameplayStatics"):GetPlayerPawn(world, 0)
    local controller = valid(pawn) and pawn.Controller
    assert(valid(world) and world:GetFullName() == world_name and valid(driver) and valid(instance)
        and valid(pawn) and pawn:IsLocallyControlled() and pawn.Dead == false
        and valid(controller) and controller:IsLocalController() and same(controller.Pawn, pawn)
        and same(pawn.Save, instance.SaveSlot_Ref), "fixture requires an isolated local stock player")
    local host = pawn:HasAuthority()
    assert(host ~= (valid(driver.ServerConnection) == true))
    local classes = artifacts()
    if action == "host-read" then
        assert(host)
        for _, class in pairs(classes) do assert(matching_items(pawn.Save, class) == 0) end
        local function flag(name)
            local key = FName(name)
            return pawn.Save.Flags:Contains(key) and pawn.Save.Flags:Find(key):get() or "-"
        end
        local row = stock_inputs(instance, pawn)
        row[#row + 1], row[#row + 2] = flag("Artifact_Value"), flag("Gear_Level")
        return table.concat(row, ",")
    end
    if action == "host-seed" then
        local stock_name, fatigue, expected = args:match("^(Player_FP_C /Game/.+)\t(%d+)\t([01])$")
        fatigue, expected = tonumber(fatigue), tonumber(expected)
        assert(host and stock_name and (fatigue == 0 or fatigue == 74 or fatigue == 75)
            and driver.ClientConnections:GetArrayNum() == 1)
        local remote = StaticFindObject(stock_name:sub(#"Player_FP_C " + 1))
        local connection = unwrap(driver.ClientConnections[1])
        assert(valid(remote) and remote:GetFullName() == stock_name and remote:HasAuthority() and not remote:IsLocallyControlled()
            and same(remote:GetWorld(), world) and valid(remote.Save) and not same(remote.Save, pawn.Save)
            and valid(connection) and same(connection.PlayerController, remote.Controller) and same(remote.Controller.Pawn, remote)
            and remote.Dead == false and not remote:IsActorTickEnabled(), "fixture requires the exact detached remote pawn")
        local detached = remote.Save
        local library = asset("/Game/Classes/Libraries/Fuctions_Lib/FL_Inventory.Default__FL_Inventory_C")
        for _, class in pairs(classes) do
            local count = matching_items(detached, class)
            if expected == 1 and count == 0 then
                local out = {}
                library:MakeDefaultItem(class, remote, out)
                local row = out.Item or out
                assert(same(row[item_class], class), "stock artifact row unavailable")
                detached.PlayerBackpack[detached.PlayerBackpack:GetArrayNum() + 1] = row
            end
            assert(matching_items(detached, class) == expected, "fixture has an unexpected artifact count")
        end
        assert(detached.PlayerRegen >= 45 and detached.PlayerRegen <= remote.MaxHealth)
        detached.PlayerHealth, detached.PlayerFood, detached.PlayerStim, detached.PlayerRads = detached.PlayerRegen - 30, 70, 0, 0
        set_fatigue(detached, fatigue)
        remote.Regen_Delay = 0
        return ("%.12g"):format(detached.PlayerRegen)
    end

    local fatigue, expected = args:match("^(%d+)\t([01])$")
    fatigue, expected = tonumber(fatigue), tonumber(expected)
    assert(action == "guest-read" and not host and (fatigue == 0 or fatigue == 74 or fatigue == 75))
    for _, class in pairs(classes) do
        if matching_items(pawn.Save, class) ~= expected then return "pending" end
    end
    assert(controller.MenuStack:GetArrayNum() == 0, "regeneration fixture requires gameplay input")
    set_fatigue(pawn.Save, fatigue)
    instance:Calc_CarryWeight()
    return table.concat(stock_inputs(instance, pawn), ",")
end

LoopInGameThreadWithDelay(40, function()
    local input = io.open(prefix .. "command.tsv", "rb")
    if not input then return end
    local data = input:read(900)
    input:close()
    if not data then return end
    local ticket, action, args = data:match("^(%x+)\t([a-z%-]+)\t?(.*)$")
    if not ticket or #ticket ~= 32 or ticket == last then return end
    last = ticket
    local ok, result = pcall(run, action, args)
    local reply = io.open(prefix .. "reply.tsv", "wb")
    if reply then
        local message = tostring(result):gsub("[\r\n\t]", " ")
        reply:write(ticket, "\t", ok and "ok" or "error", "\t", message)
        reply:close()
    end
end)

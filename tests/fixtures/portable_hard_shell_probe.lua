local mailbox = os.getenv("SILVERFISH_COOP_BRIDGE")
local lane = mailbox and mailbox:match("[/\\]portable%-title%-%x+[/\\]([%a]+)[/\\]titles[/\\]local[/\\]run[/\\]game%-bridge[/\\]%x+$")
if os.getenv("SILVERFISH_COOP_HEADLESS") ~= "1" or os.getenv("SILVERFISH_COOP_TITLE_FIXTURES") ~= "1"
    or (lane ~= "first" and lane ~= "second") then return end

local prefix = mailbox .. "/portable-hard-shell-"
local hard_shell = "/Game/Classes/Items/Artifacts/Art_HardShell.Art_HardShell_C"
local item_class = "Item_Class_3_2813641E42AA35FC0693029E4EE49F81"
local world_name = "World /Game/Classes/Maps/Maps_OverWorld/Observitory_P.Observitory_P"
local last

local function valid(object) return object and object:IsValid() end
local function same(first, second)
    return valid(first) and valid(second) and first:GetAddress() == second:GetAddress()
end

local function asset(path)
    local object = StaticFindObject(path)
    if not valid(object) then
        LoadAsset(path)
        object = StaticFindObject(path)
    end
    assert(valid(object), "unavailable stock asset " .. path)
    return object
end

local function matching_items(backpack, class)
    local count = 0
    for index = 1, backpack:GetArrayNum() do
        if same(backpack[index][item_class], class) then count = count + 1 end
    end
    return count
end

local function run(action)
    local viewport = FindFirstOf("GameViewportClient")
    local world = valid(viewport) and viewport.World
    local instance = valid(world) and world.OwningGameInstance
    local driver = valid(world) and world.NetDriver
    local pawn = valid(world) and asset("/Script/Engine.Default__GameplayStatics"):GetPlayerPawn(world, 0)
    local controller = valid(pawn) and pawn.Controller
    local host = lane == "first"
    assert(valid(world) and world:GetFullName() == world_name and valid(driver) and valid(instance)
        and (valid(driver.ServerConnection) == true) ~= host
        and valid(pawn) and pawn:HasAuthority() == host and pawn:IsLocallyControlled() and pawn.Dead == false
        and valid(controller) and controller:IsLocalController() and same(controller.Pawn, pawn)
        and same(pawn.Save, instance.SaveSlot_Ref), "Hard Shell fixture requires the local stock save owner")

    local class = asset(hard_shell)
    local default = class:GetCDO()
    assert(valid(default) and same(default:GetClass(), class) and default.Stacks == false
        and (default.ItemType == 0 or default.ForcePassives_InBackPack == true)
        and default.PassiveEffects:GetArrayNum() == 1, "Hard Shell no longer has its stock backpack passive")
    local trait = default.PassiveEffects[1]:ToString()
    assert(trait:match("^[%w_]+$"), "Hard Shell trait name unavailable")
    local backpack = pawn.Save.PlayerBackpack
    if action == "grant" then
        assert(host and controller.MenuStack:GetArrayNum() == 0 and matching_items(backpack, class) == 0,
            "stock Hard Shell grant needs an empty host backpack for this class")
        local widget_library = asset("/Script/UMG.Default__WidgetBlueprintLibrary")
        local cheats = asset("/Game/Classes/GUI/Menu_Cheats_Widget.Menu_Cheats_Widget_C")
        local widget = widget_library:Create(pawn, cheats, controller)
        assert(valid(widget) and same(widget:GetOwningPlayer(), controller), "stock grant widget unavailable")
        widget:GiveGear({class})
        assert(same(pawn.Save, instance.SaveSlot_Ref) and matching_items(pawn.Save.PlayerBackpack, class) == 1,
            "the stock grant did not put Hard Shell in the host backpack")
        return "granted"
    end
    assert(action == "read", "unexpected Hard Shell fixture request")
    local compiled = 0
    local passives = instance.PassiveEffects
    -- Read the stock cache before opening any widget or recalculating anything.
    for index = 1, passives:GetArrayNum() do
        if passives[index]:ToString() == trait then compiled = compiled + 1 end
    end
    return ("%s;%d;%d;%d"):format(trait, matching_items(backpack, class), compiled, controller.MenuStack:GetArrayNum())
end

LoopInGameThreadWithDelay(40, function()
    local input = io.open(prefix .. "command.tsv", "rb")
    if not input then return end
    local data = input:read(64)
    input:close()
    if not data then return end
    local ticket, action = data:match("^(%x+)\t([a-z]+)$")
    if not ticket or #ticket ~= 32 or ticket == last then return end
    last = ticket
    local ok, result = pcall(run, action)
    local reply = io.open(prefix .. "reply.tsv", "wb")
    if reply then
        local message = tostring(result):gsub("[\r\n\t]", " ")
        reply:write(ticket, "\t", ok and "ok" or "error", "\t", message)
        reply:close()
    end
end)

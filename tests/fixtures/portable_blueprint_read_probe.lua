local mailbox = os.getenv("SILVERFISH_COOP_BRIDGE")
if os.getenv("SILVERFISH_COOP_HEADLESS") ~= "1" or not mailbox
    or not mailbox:match("[/\\]portable%-title%-%x+[/\\]")
    or not mailbox:match("[/\\]run[/\\]game%-bridge[/\\]%x+$") then return end

local observatory = "/Game/Classes/Maps/Maps_OverWorld/Observitory_P.Observitory_P"
local inventory = "/Game/Classes/GUI/New/InventoryScreen.InventoryScreen_C"
local blueprint_page = "/Game/Classes/GUI/BluePrint_Widget.BluePrint_Widget_C"
local ingredient_card = "/Game/Classes/GUI/New/Components/BluePrint_ItemCard.BluePrint_ItemCard_C"
local item_class = "Item_Class_3_2813641E42AA35FC0693029E4EE49F81"
local item_guid = "GUID_27_E1095FFF4FE869D46C601BAD3A1A0F9A"
local item_count = "Ammo_6_4B455DAC4579E0B5AA2B1794FFE3E788"
local classes = {"BluePrint_HomeBrewMed", "BluePrint_StunBaton"}
local seed, last

local function valid(object) return object and object:IsValid() end
local function same(first, second) return valid(first) and valid(second) and first:GetAddress() == second:GetAddress() end
local function exact(object, path) return valid(object) and object:GetClass():GetFullName():match(" (%S+)$") == path end

local function asset(path)
    local object = StaticFindObject(path)
    if not valid(object) then LoadAsset(path); object = StaticFindObject(path) end
    assert(valid(object), "fixture asset unavailable: " .. path)
    return object
end

local function identity(row)
    if not row or not valid(row[item_class]) then return end
    local guid = row[item_guid]
    return ("%08X%08X%08X%08X"):format(guid.A & 0xffffffff, guid.B & 0xffffffff,
        guid.C & 0xffffffff, guid.D & 0xffffffff)
end

local function backpack_row(save, guid)
    local row
    for index = 1, save.PlayerBackpack:GetArrayNum() do
        local entry = save.PlayerBackpack[index]
        if identity(entry) == guid then
            assert(not row, "blueprint GUID duplicated")
            row = entry
        end
    end
    return row
end

local function widget(value)
    if type(value) == "userdata" and type(value.type) == "function" and value:type() == "RemoteUnrealParam" then
        return value:get()
    end
    return value
end

local function top(controller)
    local menus = controller.MenuStack
    local count = menus:GetArrayNum()
    return count > 0 and widget(menus[count]) or nil
end

local function card_for(screen, guid)
    local cards = screen.BackpackPanel.Cards
    for index = 1, cards:GetArrayNum() do
        local card = widget(cards[index])
        if valid(card) and identity(card.Item) == guid then return card end
    end
end

local function check_columns(panel, items)
    local rendered = 0
    assert(valid(panel))
    for index = 0, panel:GetChildrenCount() - 1 do
        local card = widget(panel:GetChildAt(index))
        if exact(card, ingredient_card) then
            assert(valid(card.Item) and items:Contains(card.Item)
                and card.Ammount == items:Find(card.Item):get(), "stock recipe card differs from authored data")
            rendered = rendered + 1
        end
    end
    assert(rendered > 0 and rendered == #items, "stock recipe column did not render")
    return rendered
end

local function run(action, argument)
    local viewport = FindFirstOf("GameViewportClient")
    local world = valid(viewport) and viewport.World
    local driver = valid(world) and world.NetDriver
    local pawn = valid(world) and asset("/Script/Engine.Default__GameplayStatics"):GetPlayerPawn(world, 0)
    local controller = valid(pawn) and pawn.Controller
    assert(valid(world) and world:GetFullName() == "World " .. observatory and valid(driver) and valid(pawn)
        and pawn:IsLocallyControlled() and valid(controller) and controller:IsLocalController()
        and same(controller.Pawn, pawn) and same(pawn.Save, world.OwningGameInstance.SaveSlot_Ref),
        "fixture exact private player scope unavailable")
    if action == "host-seed" then
        assert(pawn:HasAuthority() and not valid(driver.ServerConnection) and #driver.ClientConnections == 1 and not seed)
        local name = argument:match("^Player_FP_C (.+)$")
        local peer = name and StaticFindObject(name)
        assert(valid(peer) and peer:GetFullName() == argument and peer:HasAuthority() and not peer:IsLocallyControlled()
            and same(peer:GetWorld(), world) and valid(peer.Save) and not same(peer.Save, pawn.Save))
        seed = {peer = peer, save = peer.Save, ids = {}}
        local factory = asset("/Game/Classes/Libraries/Fuctions_Lib/FL_Inventory.Default__FL_Inventory_C")
        for _, name in ipairs(classes) do
            local class = asset(("/Game/Classes/Items/Books_Items/%s.%s_C"):format(name, name))
            local out = {}
            factory:MakeDefaultItem(class, peer, out)
            local row = out.Item or out
            local guid = identity(row)
            assert(guid and guid:find("[^0]") and same(row[item_class], class))
            seed.save.PlayerBackpack[seed.save.PlayerBackpack:GetArrayNum() + 1] = row
            seed.ids[#seed.ids + 1] = guid
        end
        return table.concat(seed.ids, ",")
    elseif action == "host-state" then
        assert(seed and pawn:HasAuthority() and not valid(driver.ServerConnection) and same(seed.peer.Save, seed.save))
        local counts = {}
        for _, guid in ipairs(seed.ids) do
            assert(not backpack_row(pawn.Save, guid), "guest blueprint reached host inventory")
            counts[#counts + 1] = assert(backpack_row(seed.save, guid), "guest blueprint lost by authority")[item_count]
        end
        return table.concat({counts[1], counts[2], pawn.Save.PlayerBackpack:GetArrayNum(),
            pawn.Save.JournalEntries:GetArrayNum(), #pawn.Save.ActiveQuests, seed.save.JournalEntries:GetArrayNum(),
            #seed.save.ActiveQuests}, ",")
    end

    assert(not pawn:HasAuthority() and valid(driver.ServerConnection), "fixture expected a connected local guest")
    local row = backpack_row(pawn.Save, argument)
    if action == "guest-item" then return row and tostring(row[item_count]) or "pending" end
    assert(row, "guest blueprint unavailable")
    local screen = top(controller)
    if action == "guest-close" then
        assert(exact(screen, blueprint_page))
        screen:RemoveSelf()
        assert(exact(top(controller), inventory), "blueprint did not return to the backpack")
        return "backpack"
    end
    if action == "guest-read" or action == "guest-drag" then
        assert(exact(screen, inventory) and same(screen:GetOwningPlayer(), controller))
        local manager, card = screen.ItemManager, assert(card_for(screen, argument), "blueprint card missing")
        assert(same(card.ItemManager, manager) and same(card.InventoryWidget, screen.BackpackPanel))
        if action == "guest-read" then
            manager:OpenContextMenu(card)
            local menu = manager.ItemContextMenu
            assert(same(menu["Item Card"], card) and valid(menu.Button_Use) and menu.Button_Use:IsVisible(),
                "blueprint Read option missing")
            menu:BndEvt__ItemContextMenu_Button_Use_K2Node_ComponentBoundEvent_1_Pressed__DelegateSignature()
        else
            manager.HoveredCard = card
            manager:InitiateItemTake()
            manager:FinalTakeItem()
            assert(manager.HoldingItem and identity(manager.HeldItem) == argument, "blueprint cursor failed")
            manager:InsertItem(screen.PlayerCard, -1)
            assert(not manager.HoldingItem, "blueprint cursor was not released")
        end
        screen = top(controller)
        assert(exact(screen, blueprint_page) and same(screen:GetOwningPlayer(), controller) and screen:IsInViewport(),
            "stock blueprint page did not open")
        local defaults = row[item_class]:GetCDO()
        assert(screen.CraftingIndex == defaults["Crafting Index"] and screen.Title:ToString() == defaults.Title:ToString(),
            "stock blueprint page did not load the selected blueprint")
        local craft = screen.Craft_Data
        local ingredients = check_columns(screen.VerticalBox_Comp, craft.Items_Give_20_B4929C76420B737D08B6E7A56384E8EC)
        local products = check_columns(screen.VerticalBox_Product, craft.Items_Recive_22_BF8DA3D74F10EFDF07693DB9957DFFCD)
        local retained = assert(backpack_row(pawn.Save, argument), "guest read removed the blueprint")
        return table.concat({argument, retained[item_count], screen.CraftingIndex, ingredients, products}, ",")
    end
    error("unknown blueprint fixture action")
end

LoopInGameThreadWithDelay(40, function()
    local input = io.open(mailbox .. "/portable-blueprint-read-command.tsv", "rb")
    if not input then return end
    local data = input:read(1024)
    input:close()
    if not data then return end
    local ticket, action, argument = data:match("^(%x+)\t([a-z%-]+)\t?(.*)$")
    if not ticket or #ticket ~= 32 or ticket == last then return end
    last = ticket
    local ok, result = pcall(run, action, argument)
    local output = io.open(mailbox .. "/portable-blueprint-read-reply.tsv", "wb")
    if output then
        local message = tostring(result):gsub("[\r\n\t]", " ")
        output:write(ticket, "\t", ok and "ok" or "error", "\t", message)
        output:close()
    end
end)

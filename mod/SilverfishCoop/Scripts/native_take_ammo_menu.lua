local take_ammo = {}
local profiles = require("guest_weapon_registry")

local open_menu = "/Game/Classes/GUI/New/Components/ItemManager.ItemManager_C:OpenContextMenu"
local context_menu = "/Game/Classes/GUI/New/Components/ItemContextMenu.ItemContextMenu_C"
local inventory_panel = "/Game/Classes/GUI/New/Components/InventoryPanel.InventoryPanel_C"
local item_card = "/Game/Classes/GUI/New/Components/ItemCard.ItemCard_C"
local menu_button = "/Game/Classes/GUI/SubWidgets/Button_Default_Widget.Button_Default_Widget_C"
local item_class = "Item_Class_3_2813641E42AA35FC0693029E4EE49F81"
local item_ammo = "Ammo_6_4B455DAC4579E0B5AA2B1794FFE3E788"
local sources = {}
local hook

local function valid(object)
    return object ~= nil and object ~= false and object:IsValid()
end

local function same(first, second)
    return valid(first) and valid(second) and first:GetAddress() == second:GetAddress()
end

local function exact(object, path)
    return valid(object) and same(object:GetClass(), StaticFindObject(path))
end

local function backpack_card(panel, card)
    if not exact(panel, inventory_panel) or not same(card.InventoryWidget, panel) then return false end
    local cards = panel.Cards
    local count = cards:GetArrayNum()
    if count < 1 or count > 4096 then return false end
    for index = 1, count do
        local widget = cards[index]
        if widget and type(widget.type) == "function" and widget:type() == "RemoteUnrealParam" then
            widget = widget:get()
        end
        if same(widget, card) then return true end
    end
    return false
end

function take_ammo.button(screen, equipped_card)
    local manager = screen.ItemManager
    local menu = valid(manager) and manager.ItemContextMenu
    if not exact(menu, context_menu) or not same(menu.ItemManager, manager) or not menu:IsVisible() then return end
    local card = menu["Item Card"]
    if not exact(card, item_card) or not same(card.ItemManager, manager)
        or (not backpack_card(screen.BackpackPanel, card) and not (equipped_card and equipped_card(screen, card))) then return end
    local class = card.Item[item_class]
    local path = valid(class) and class:GetFullName():match("^BlueprintGeneratedClass (.+)$")
    local count, maximum = card.Item[item_ammo], profiles.magazine_capacity[path]
    if not maximum or math.type(count) ~= "integer" or count < 1 or count > maximum then return end
    local button = menu.Button_SplitStack
    if exact(button, menu_button) then return button end
end

function take_ammo.watch(source)
    if not hook then
        if type(RegisterHook) ~= "function" or not valid(StaticFindObject(open_menu)) then return false end
        hook = RegisterHook(open_menu, function(context)
            local manager = context:get()
            for _, resolve in ipairs(sources) do
                local screen, equipped_card = resolve(manager)
                if screen then
                    local button = take_ammo.button(screen, equipped_card)
                    if button then
                        button:UpdateText(FText("TAKE AMMO"))
                        button:SetVisibility(0)
                    end
                    return
                end
            end
        end)
        if not hook then return false end
    end
    sources[#sources + 1] = source
    return true
end

return take_ammo

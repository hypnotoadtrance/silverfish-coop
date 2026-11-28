local bridge = os.getenv("SILVERFISH_COOP_BRIDGE")
if os.getenv("SILVERFISH_COOP_HEADLESS") ~= "1" or os.getenv("SILVERFISH_COOP_TITLE_FIXTURES") ~= "1"
    or not bridge or not bridge:match("[/\\]portable%-title%-%x+[/\\][%a]+[/\\]titles[/\\]local[/\\]run[/\\]game%-bridge[/\\]%x+$") then return end

local prefix = bridge .. "/broker-safehouse-"
local world_name = "/Game/Classes/Maps/Maps_SafeZones/Shop_BlackMarket_01.Shop_BlackMarket_01"
local level = world_name .. ":PersistentLevel."
local board_path = level .. "BountyBoard_BP_C_0"
local broker_path = level .. "NPC_Broker_C_1"
local interact_path = level .. "Generic_Interact_BP_C_1"
local interact_class = "/Game/Classes/ScriptingActors/Generic_Interact_BP.Generic_Interact_BP_C"
local log_class = "/Game/Classes/GUI/Menu_QuestLog_Widget.Menu_QuestLog_Widget_C"
local dialogue_class = "/Game/Classes/GUI/Dialogue_Widget.Dialogue_Widget_C"
local response_class = "/Game/Classes/GUI/SubWidgets/PlayerResponce_Widget.PlayerResponce_Widget_C"
local turnin_class = "/Game/Classes/GUI/SubWidgets/Quest_TurnIn_Widget.Quest_TurnIn_Widget_C"
local step = "Current_Step_40_D0772E7742BFEF4B5AFE66AECB42B01A"
local final = "Objective_FinalStep_57_F5A16DBF4E231A030BBD9F864F62A14B"
local cash = "Reward_Cash_24_CDC8F5D24E1EBE65914E3B88621E50D0"
local xp = "Reward_PlayerXp_44_8ED601354EEC8BFBAC19B8BE0F25C797"
local objectives = "Objective_Items_56_9FD46BE9431873A188AED4B08F0AF083"
local pings = "GlobalPings_38_DB12D37348CDE946D7BA20BD3DE97CDD"
local statics = StaticFindObject("/Script/Engine.Default__GameplayStatics")
local completed, active, responded, deadline

local function valid(value) return value and value:IsValid() end
local function same(a, b) return valid(a) and valid(b) and a:GetAddress() == b:GetAddress() end
local function exact(value, class) return valid(value) and same(value:GetClass(), StaticFindObject(class)) end
local function name(value) return type(value) == "userdata" and value:ToString() or value end
local function square(a, b) return (a.X-b.X)^2 + (a.Y-b.Y)^2 + (a.Z-b.Z)^2 end

local function top(controller)
    local stack = controller.MenuStack
    local length = stack:GetArrayNum()
    local menu = length > 0 and stack[length]
    return menu and type(menu.type) == "function" and menu:type() == "RemoteUnrealParam" and menu:get() or menu
end

local function select_actors(world)
    local board, broker, interaction = StaticFindObject(board_path), StaticFindObject(broker_path), StaticFindObject(interact_path)
    assert(valid(board) and valid(broker) and broker.Alive == true and exact(interaction, interact_class)
        and same(board:GetWorld(), world) and same(broker:GetWorld(), world) and same(interaction:GetWorld(), world),
        "The placed Black Market board and Broker interaction are required")
    return board, broker, interaction
end

local function in_approach(pawn, point, board, broker, interaction)
    local radius = pawn.InteractionRange ^ 2
    return square(point, broker:K2_GetActorLocation()) <= radius
        and square(point, interaction.Box:K2_GetComponentLocation()) <= radius
        and square(point, board:K2_GetActorLocation()) > radius
        and square(point, board.Box:K2_GetComponentLocation()) > radius
end

local function position(world, host, board, broker, interaction)
    local connections = world.NetDriver.ClientConnections
    assert(host:HasAuthority() and connections:GetArrayNum() == 1)
    local pawn = connections[1].PlayerController.Pawn
    assert(valid(pawn) and pawn:HasAuthority() and not pawn:IsLocallyControlled()
        and same(pawn:GetWorld(), world) and valid(pawn.Save) and not same(pawn.Save, host.Save))
    local center = interaction.Box:K2_GetComponentLocation()
    local trace = StaticFindObject("/Script/Engine.Default__KismetSystemLibrary")
    local color, ignore = {R = 0, G = 0, B = 0, A = 0}, {host, pawn, broker, interaction}
    for _, delta in ipairs({{0, -150}, {-130, -100}, {130, -100}, {0, 120}}) do
        local x, y = center.X + delta[1], center.Y + delta[2]
        local out = {}
        local found = trace:LineTraceSingle(pawn, {X = x, Y = y, Z = center.Z + 250},
            {X = x, Y = y, Z = center.Z - 380}, 0, false, ignore, 0, out, true, color, color, 0)
        local hit = out.OutHit or out
        if found == true and hit.ImpactNormal.Z >= 0.7 then
            local target = {X = x, Y = y, Z = hit.ImpactPoint.Z + pawn.CapsuleComponent:GetScaledCapsuleHalfHeight() + 2}
            if in_approach(pawn, target, board, broker, interaction) and pawn:K2_TeleportTo(target, pawn:K2_GetActorRotation()) then
                local actual = pawn:K2_GetActorLocation()
                assert(square(actual, target) <= 625 and in_approach(pawn, actual, board, broker, interaction))
                pawn:ForceNetUpdate()
                return ("%.2f,%.2f,%.2f"):format(actual.X, actual.Y, actual.Z)
            end
        end
    end
    error("No reachable floor remained within Broker range and outside board range", 0)
end

local function stock_board(menu, board)
    return exact(menu, log_class) and menu.BountyBoard == true and same(menu.BountyBoard_Ref, board)
end

local function quest_row(save, key)
    local quests = save.ActiveQuests
    if quests:Contains(key) then return quests:Find(key):get() end
end

local function run(command, token, world, pawn)
    local board, broker, interaction = select_actors(world)
    local controller, instance = pawn.Controller, world.OwningGameInstance
    assert(valid(pawn.Save) and same(pawn.Save, instance.SaveSlot_Ref))
    local key = FName("SH_Lake", EFindName.FNAME_Find)
    assert(key:ToString() == "SH_Lake")
    local row = quest_row(pawn.Save, key)
    if command == "journal" then return row and tostring(row[step]) or "-" end
    if command == "stage" then
        assert(pawn:HasAuthority() and not row, "Only the paired host can stage the missing Safe-House objective")
        instance:AddQuest_ByName(key)
        row = quest_row(pawn.Save, key)
        assert(row and row[step] == 1 and row[final] == 2 and row[cash] == 650 and row[xp] == 1
            and row[objectives]:GetArrayNum() == 0, "Unexpected cooked Safe-House contract")
        row[step] = row[final]
        assert(quest_row(pawn.Save, key)[step] == 2)
        return "2"
    end
    if command == "position" then return position(world, pawn, board, broker, interaction) end
    assert(not pawn:HasAuthority())
    local menu = top(controller)
    if command == "talk" then
        assert(in_approach(pawn, pawn:K2_GetActorLocation(), board, broker, interaction))
        if token ~= active then
            assert(not top(controller) and valid(interaction.Box) and same(interaction.Box:GetOwner(), interaction))
            active, responded, deadline = token, false, os.time() + 14
            -- The placed interaction's Player_Activated delegate invokes the level's Talk_Broker event.
            interaction:SendInteractionToActor(pawn, interaction.Box)
            return
        end
        assert(os.time() < deadline, "The stock Broker response did not open the board")
        if stock_board(menu, board) then return tostring(menu:GetAddress()) end
        if not responded and exact(menu, dialogue_class) then
            local responses = menu.VerticalBox_PlayerResponces
            for index = 0, math.min(responses:GetChildrenCount(), 16) - 1 do
                local choice = responses:GetChildAt(index)
                if exact(choice, response_class) and same(choice.ParentWidget_Ref, menu) then
                    local signals = choice.Entry[pings]
                    if signals:GetArrayNum() == 1 and name(signals[1]) == "Open_BountyBoard" then
                        responded = true
                        choice:BndEvt__PlayerResponce_Widget_Button_0_K2Node_ComponentBoundEvent_1_OnButtonClickedEvent__DelegateSignature()
                        return
                    end
                end
            end
        end
        return
    end
    if command == "close" then
        for _ = 1, 4 do
            if not valid(menu) then return "closed" end
            assert(stock_board(menu, board) or exact(menu, dialogue_class), menu:GetFullName())
            controller:CloseMenu({})
            local next_menu = top(controller)
            assert(not same(next_menu, menu))
            menu = next_menu
        end
        error("The stock Broker menus did not close", 0)
    end
    assert(command == "ready" or command == "turnin")
    assert(stock_board(menu, board) and in_approach(pawn, pawn:K2_GetActorLocation(), board, broker, interaction))
    local ready = menu.VerticalBox_CompletedList
    local count, selected = ready:GetChildrenCount()
    assert(count >= 0 and count <= 128)
    for i = 0, count - 1 do
        local item = ready:GetChildAt(i)
        if exact(item, turnin_class) and same(item.QuestLog_MenuRef, menu) and name(item.Quest_IDTag) == "SH_Lake" then
            assert(not selected)
            selected = item
        end
    end
    if command == "ready" then return selected and tostring(menu:GetAddress()) or "absent" end
    assert(selected, "The native Broker board did not offer the Safe-House turn-in")
    selected:BndEvt__Quest_TurnIn_Widget_Button_K2Node_ComponentBoundEvent_2_OnButtonReleasedEvent__DelegateSignature()
    return "clicked"
end

LoopInGameThreadWithDelay(50, function()
    local file = io.open(prefix .. "command.tsv", "rb")
    if not file then return end
    local line = file:read(96)
    file:close()
    local token, command
    if line then token, command = line:match("^([0-9a-f]+)\t([a-z]+)%s*$") end
    if not token or #token ~= 32 or token == completed then return end
    local viewport = FindFirstOf("GameViewportClient")
    local world = valid(viewport) and viewport.World
    if not valid(world) or world:GetFullName() ~= "World " .. world_name then return end
    local driver, pawn = world.NetDriver, statics:GetPlayerPawn(world, 0)
    if not valid(driver) or not same(driver.World, world) or not valid(pawn) or not pawn:IsLocallyControlled()
        or not same(pawn:GetWorld(), world) or pawn:HasAuthority() == (valid(driver.ServerConnection) == true) then return end
    local ok, result = pcall(run, command, token, world, pawn)
    if not ok or result then
        completed = token
        local reply = assert(io.open(prefix .. "reply.tsv", "wb"))
        reply:write(token, "\t", ok and "ok" or "error", "\t", tostring(result))
        reply:close()
    end
end)

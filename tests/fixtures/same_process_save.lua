-- Test-only UE4SS entry for an isolated stock title.
local root = os.getenv("SILVERFISH_SAME_PROCESS_SAVE_PROOF")
local mailbox = os.getenv("SILVERFISH_COOP_BRIDGE")
local grouped = root == nil
if os.getenv("SILVERFISH_COOP_HEADLESS") ~= "1" then return end
if grouped then
    if os.getenv("SILVERFISH_COOP_TITLE_FIXTURES") ~= "1"
        or os.getenv("SILVERFISH_COOP_INSTALLED_TITLE") ~= "1" or not mailbox
        or not mailbox:match("[\\/]portable%-title%-%x+[\\/].+[\\/]game%-bridge[\\/]%x+$") then return end
elseif not root:match("[\\/]same%-save%-%x+$") then return end
local save_scope = require("native_save_scope")

local statics_path = "/Script/Engine.Default__GameplayStatics"
local system_path = "/Script/Engine.Default__KismetSystemLibrary"
local instance_path = "/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C"
local save_path = "/Game/Classes/Global/SaveGame_BP.SaveGame_BP_C"
local config_path = "BlueprintGeneratedClass /Game/Classes/Global/Settings_Config_BP.Settings_Config_BP_C"
local stock_world = "World /Game/Classes/Maps/MainMenu_P.MainMenu_P"
local title_class = "MainMenu_Widget_C"
local loading_package = "/Game/Classes/Maps/UtilityMaps/LoadingArea_P"
local loading_world = "World " .. loading_package .. ".LoadingArea_P"
local destination_world = "World /Game/Classes/Maps/Maps_OverWorld/Observitory_P.Observitory_P"
local widgets_path = "/Script/UMG.Default__WidgetBlueprintLibrary"
local manage_path = "/Game/Classes/GUI/ManageSaves_Widget.ManageSaves_Widget_C"
local slot = "SameProcessCanary"
local profile = root and root .. "/game-user/Saved/SaveGames"
local scope_id, other_id = string.rep("a", 32), string.rep("b", 32)
local coop_profile = profile and profile .. "/SilverfishCoop/" .. scope_id
local other_profile = profile and profile .. "/SilverfishCoop/" .. other_id
local mode, ran, active = "solo", false, false
local routes = {solo = {}, coop = {}, other = {}}
local config_candidate, stable_samples = nil, 0
local pending, pending_other, original_state
local native_routes = {select = 0, release = 0, wrong_release = 0}
local preferences = {FOV = 88, MouseSensitivity = 0.75, VolumeMaster = 0.375, VolumetricFog = false}

local function text(value)
    return type(value) == "userdata" and value:ToString() or value
end

local function normalized(path)
    return (path:gsub("\\", "/"):gsub("//+", "/"):gsub("/+$", ""):lower())
end

local function valid(object)
    return object ~= nil and object ~= false and object:IsValid()
end

local function require_that(test, failure)
    if not test then error(failure, 0) end
end

local function report(state, message)
    local path = root .. "/proof.tsv"
    local stream = assert(io.open(path .. ".tmp", "wb"))
    assert(stream:write(state, "\t", tostring(message):gsub("[\r\n\t]", " "), "\n"))
    for _, side in ipairs({"solo", "coop", "other"}) do
        for _, name in ipairs({"save", "load", "exists", "delete", "find", "async_load", "async_save"}) do
            assert(stream:write(side, "\t", name, "\t", tostring(routes[side][name] or 0), "\n"))
        end
    end
    if grouped then
        for _, name in ipairs({"select", "release", "wrong_release"}) do
            assert(stream:write("native\t", name, "\t", tostring(native_routes[name]), "\n"))
        end
    end
    stream:close()
    assert(os.rename(path .. ".tmp", path))
end

local function assert_equal(actual, expected, failure)
    require_that(actual == expected, failure .. " actual=" .. tostring(actual))
end

local function count(name)
    routes[mode][name] = (routes[mode][name] or 0) + 1
end

local function observe_slot(name, parameter, user)
    if not active or user:get() ~= 0 then return end
    local actual = text(parameter:get())
    local scope = mode == "coop" and scope_id or mode == "other" and other_id
    if actual == slot or scope and type(actual) == "string"
        and actual:gsub("\\\\", "/") == "SilverfishCoop/" .. scope .. "/" .. slot then count(name) end
end

local route_hooks = {}
local function install_route_witnesses()
    local function watch(path, observer)
        local pre, post = RegisterHook(path, observer)
        route_hooks[#route_hooks + 1] = {path, pre, post}
    end

    watch("/Script/Engine.GameplayStatics:SaveGameToSlot", function(_, _, parameter, user)
        observe_slot("save", parameter, user)
    end)
    watch("/Script/Engine.GameplayStatics:LoadGameFromSlot", function(_, parameter, user)
        observe_slot("load", parameter, user)
    end)
    watch("/Script/Engine.GameplayStatics:DoesSaveGameExist", function(_, parameter, user)
        observe_slot("exists", parameter, user)
    end)
    watch("/Script/Engine.GameplayStatics:DeleteGameInSlot", function(_, parameter, user)
        observe_slot("delete", parameter, user)
    end)
    watch("/Script/Engine.AsyncActionHandleSaveGame:AsyncLoadGameFromSlot", function(_, context, parameter, user)
        if not pending or mode ~= "coop" then return end
        local actor = context:get()
        local world = valid(actor) and actor:GetWorld()
        if valid(world) and world:GetFullName() == loading_world then observe_slot("async_load", parameter, user) end
    end)
    watch("/Script/Engine.AsyncActionHandleSaveGame:AsyncSaveGameToSlot", function(_, _, _, parameter, user)
        observe_slot("async_save", parameter, user)
    end)
    watch("/Script/BlueprintFileUtils.BlueprintFileUtilsBPLibrary:FindFiles", function(_, directory, _, extension)
        if not active or text(extension:get()) ~= ".sav" then return end
        local actual = text(directory:get())
        if type(actual) ~= "string" then return end
        actual = normalized(actual)
        local selected_profile = mode == "coop" and coop_profile or mode == "other" and other_profile or profile
        if actual == normalized(profile) or actual == normalized(selected_profile) then count("find") end
    end)
end

local function slurp(path)
    local stream, detail = io.open(path, "rb")
    require_that(stream, tostring(detail))
    local data = stream:read("*a")
    stream:close()
    return data
end

local function snapshot_save(name, path)
    local data = slurp(path)
    require_that(#data > 16 and data:sub(1, 4) == "GVAS", "invalid save bytes for " .. name)
    local packet = assert(io.open(root .. "/" .. name .. ".sav", "wb"))
    assert(packet:write(data))
    packet:close()
    return data
end

local function recent(instance, expected)
    local output = {}
    instance:Find_MostRecentSaveFile(output, output)
    assert_equal(output.SaveFileFound, expected ~= nil, mode .. " recent-save lookup")
    if expected ~= nil then
        require_that(valid(output.Save), mode .. " missing recent-save object")
        assert_equal(output.Save.PlayerHealth, expected, mode .. " recent-save data")
    end
end

local function check_preferences(config)
    require_that(valid(config) and config:GetClass():GetFullName() == config_path, "stock settings object unavailable")
    for field, expected in pairs(preferences) do
        assert_equal(config[field], expected, "the mode switch changed " .. field)
    end
end

local function prove_manage_saves(controller)
    local widget_class = StaticFindObject(manage_path)
    if not valid(widget_class) then
        LoadAsset(manage_path)
        widget_class = StaticFindObject(manage_path)
    end
    local library = StaticFindObject(widgets_path)
    require_that(valid(widget_class) and valid(library), "stock Manage Saves widget unavailable")
    local screen = library:Create(controller, widget_class, controller)
    require_that(valid(screen) and screen:GetClass():GetAddress() == widget_class:GetAddress(), "wrong Manage Saves widget")
    local observed = routes[mode].find
    screen:Setup()
    if routes[mode].find == observed then screen:AddToViewport(0) end
    require_that(routes[mode].find > observed, "stock Manage Saves did not enumerate saves")
    screen:RemoveFromParent()
end

local function assert_native_scope(id)
    if grouped then assert_equal(SilverfishSelectedNativeSaveScope(), id, "native selected save scope") end
end

local function select_scope(id)
    save_scope.select(id)
    assert_native_scope(id)
    native_routes.select = native_routes.select + 1
end

local function release_scope(id)
    save_scope.release(id)
    assert_native_scope(nil)
    native_routes.release = native_routes.release + 1
end

local function prepare(controller, instance, statics, save_class, stock_save)
    local config = instance.GamePlay_Config
    require_that(valid(config) and config:GetClass():GetFullName() == config_path, "stock settings object unavailable")
    original_state = {instance = instance, stock_save = stock_save, slot_name = text(instance.CurrentSaveSlot),
                      autosave = instance.SaveAfterTransition, save_exists = instance.SaveFileExists}
    if grouped then
        assert_native_scope(nil)
        require_that(not statics:DoesSaveGameExist(slot, 0), "the temporary solo slot already exists")
        original_state.verified_new_slot = true
        for field in pairs(preferences) do preferences[field] = config[field] end
    else
        for field, value in pairs(preferences) do config[field] = value end
        require_that(statics:SaveGameToSlot(config, "Config", 0), "the stock settings slot did not save")
    end
    check_preferences(statics:LoadGameFromSlot("Config", 0))
    snapshot_save("config-before", profile .. "/Config.sav")
    local canary = statics:CreateSaveGameObject(save_class)
    require_that(valid(canary) and (not valid(stock_save) or canary:GetAddress() ~= stock_save:GetAddress()),
        "stock canary save unavailable")
    active = true
    instance.SaveSlot_Ref = canary
    canary.Level = "CrossRoads_P"
    canary.PlayerHealth = 119
    instance:Save_GameState(slot, true)
    local solo_bytes = snapshot_save("solo-before", profile .. "/" .. slot .. ".sav")
    recent(instance, 119)

    select_scope(scope_id)
    mode = "coop"
    recent(instance, nil)
    canary.Level = "Observitory_P"
    canary.PlayerHealth = 202
    instance:Save_GameState(slot, true)
    local coop_bytes = snapshot_save("coop-before-delete", coop_profile .. "/" .. slot .. ".sav")
    require_that(solo_bytes ~= coop_bytes, "solo and co-op saves contain identical data")
    recent(instance, 202)
    check_preferences(statics:LoadGameFromSlot("Config", 0))
    local escaped = grouped and slot .. "_Escape" or "ScopeEscape"
    require_that(not statics:SaveGameToSlot(canary, "../../" .. escaped, 0), "an invalid save slot was accepted")
    local wrong_release = pcall(save_scope.release, other_id)
    require_that(not wrong_release, "another scope released the active campaign")
    assert_native_scope(scope_id)
    native_routes.wrong_release = native_routes.wrong_release + 1
    release_scope(scope_id)
    select_scope(other_id)
    mode = "other"
    recent(instance, nil)
    canary.Level = "DeadBridge_P"
    canary.PlayerHealth = 303
    local async = StaticFindObject("/Script/Engine.Default__AsyncActionHandleSaveGame")
    local request = valid(async) and async:AsyncSaveGameToSlot(controller, canary, slot, 0)
    require_that(valid(request), "stock save action was unavailable")
    request:Activate()
    pending_other = {instance = instance, solo_bytes = solo_bytes}
end

local function finish_other(statics, world)
    local file = io.open(other_profile .. "/" .. slot .. ".sav", "rb")
    if not file then return end
    local data = file:read("*a")
    file:close()
    if #data <= 16 then return end
    local instance = pending_other.instance
    local controller = statics:GetPlayerController(world, 0)
    recent(instance, 303)
    snapshot_save("other-after-async-save", other_profile .. "/" .. slot .. ".sav")
    release_scope(other_id)
    select_scope(scope_id)
    mode = "coop"
    recent(instance, 202)
    prove_manage_saves(controller)
    pending, pending_other = pending_other, nil
    instance.CurrentSaveSlot = slot
    statics:OpenLevel(controller, FName(loading_package), true, "")
end

local function verify_loaded(statics, world)
    local instance = statics:GetGameInstance(world)
    require_that(valid(instance) and instance:GetAddress() == pending.instance:GetAddress(),
        "stock GameInstance changed during loading")
    require_that(valid(instance.SaveSlot_Ref), "the stock loading map did not adopt a save")
    assert_equal(routes.coop.async_load, 1, "stock asynchronous load count")
    assert_equal(text(instance.SaveSlot_Ref.Level), "Observitory_P", "stock asynchronous save level")
    assert_equal(instance.SaveSlot_Ref.PlayerHealth, 202, "stock asynchronous save health")
    instance:Clear_SaveSlot(slot)
    recent(instance, nil)
    local controller = statics:GetPlayerController(world, 0)
    require_that(valid(controller), "the loaded campaign controller was unavailable")
    pending.returning = true
    statics:OpenLevel(controller, FName("/Game/Classes/Maps/MainMenu_P"), true, "")
end

local function verify_returned(statics)
    local instance = pending.instance
    release_scope(scope_id)
    mode = "solo"
    recent(instance, 119)
    require_that(pending.solo_bytes == slurp(profile .. "/" .. slot .. ".sav"), "co-op altered solo save bytes")
    check_preferences(instance.GamePlay_Config)
    check_preferences(statics:LoadGameFromSlot("Config", 0))
    snapshot_save("config-after", profile .. "/Config.sav")
end

local function restore_original(statics)
    if not original_state then return end
    local previous = original_state
    local instance = previous.instance
    if grouped then
        local selected = save_scope.selected()
        if selected == scope_id or selected == other_id then release_scope(selected) end
        assert_native_scope(nil)
        if previous.verified_new_slot and statics:DoesSaveGameExist(slot, 0) then
            require_that(statics:DeleteGameInSlot(slot, 0), "temporary solo save could not be removed")
        end
    end
    instance.CurrentSaveSlot = previous.slot_name
    if grouped and not valid(previous.stock_save) and previous.save_exists then
        local recent_save = {}
        instance:Find_MostRecentSaveFile(recent_save, recent_save)
        instance.SaveSlot_Ref = valid(recent_save.Save) and recent_save.Save or nil
    else
        instance.SaveSlot_Ref = valid(previous.stock_save) and previous.stock_save or nil
    end
    instance.SaveAfterTransition = previous.autosave
    instance.SaveFileExists = previous.save_exists
end

local function finish(statics, ok, failure)
    active, mode = false, "solo"
    local cleaned, cleanup_failure = pcall(restore_original, statics)
    for index = #route_hooks, 1, -1 do
        local removed, hook_failure = pcall(UnregisterHook, table.unpack(route_hooks[index]))
        if cleaned and not removed then cleaned, cleanup_failure = false, hook_failure end
    end
    route_hooks = {}
    if not cleaned then failure = (failure and tostring(failure) .. " / " or "") .. tostring(cleanup_failure) end
    pending, pending_other = nil, nil
    report(ok and cleaned and "verified" or "failed", failure or "stock save menus, asynchronous save and load shared one process")
    return true
end

local function tick()
    local viewport = FindFirstOf("GameViewportClient")
    local world = valid(viewport) and viewport.World
    if not valid(world) then return end
    if pending then
        if pending.returning then
            local title = world:GetFullName() == stock_world and FindFirstOf(title_class)
            local statics = StaticFindObject(statics_path)
            if not valid(title) or not title:IsInViewport() or not title:IsVisible() or not valid(statics) then return end
            return finish(statics, pcall(verify_returned, statics))
        end
        if world:GetFullName() ~= destination_world then return end
        local statics = StaticFindObject(statics_path)
        if not valid(statics) then return end
        local ok, failure = pcall(verify_loaded, statics, world)
        if not ok then return finish(statics, false, failure) end
        return
    end
    if pending_other then
        local statics = StaticFindObject(statics_path)
        if not valid(statics) or world:GetFullName() ~= stock_world then return end
        local ok, failure = pcall(finish_other, statics, world)
        if not ok then return finish(statics, false, failure) end
        return
    end
    if ran then return true end
    if world:GetFullName() ~= stock_world then return end
    local title = FindFirstOf(title_class)
    if not valid(title) or not title:IsInViewport() or not title:IsVisible() then return end
    local statics, system = StaticFindObject(statics_path), StaticFindObject(system_path)
    if not valid(statics) or not valid(system) then return end
    local controller = statics:GetPlayerController(world, 0)
    if not valid(controller) then return end
    local instance = statics:GetGameInstance(controller)
    local stock_save = valid(instance) and instance.SaveSlot_Ref
    if not valid(instance) then return end
    local config = io.open(profile .. "/Config.sav", "rb")
    if not config then return end
    local contents = config:read("*a")
    config:close()
    if contents == config_candidate then
        stable_samples = stable_samples + 1
    else
        config_candidate, stable_samples = contents, 0
    end
    -- The stock title can write Config again after initially creating the slot.
    if stable_samples < 10 then return end
    ran = true
    local ok, failure = pcall(function()
        local save_class = StaticFindObject(save_path)
        if not valid(save_class) then LoadAsset(save_path); save_class = StaticFindObject(save_path) end
        require_that(instance:GetClass():GetFullName() == "BlueprintGeneratedClass " .. instance_path
            and valid(save_class), "unexpected stock GameInstance or SaveGame class")
        local actual = normalized(text(system:GetProjectSavedDirectory()) .. "/SaveGames")
        require_that(actual == normalized(profile), "unexpected stock saved directory: " .. actual)
        -- These reflected hooks belong only to the private routing canary.
        install_route_witnesses()
        prepare(controller, instance, statics, save_class, stock_save)
    end)
    if not ok then return finish(statics, false, failure) end
end

-- The portable fixture observes the stock session teardown in memory. The
-- separate same-name canary proof runs only when its explicit command arms it.
local diagnostics = {}
local function save_lifecycle_failure(name, rows)
    if diagnostics[name] then return end
    diagnostics[name] = true
    pcall(function()
        local path = mailbox .. "/native-save-" .. name .. "-failure.tsv"
        local stream = assert(io.open(path .. ".tmp", "wb"))
        for _, row in ipairs(rows) do
            assert(stream:write(row[1], "\t", tostring(row[2]):gsub("[\r\n\t]", " "):sub(1, 512), "\n"))
        end
        stream:close()
        assert(os.rename(path .. ".tmp", path))
    end)
end

local function install_lifecycle_witness()
    local prepare, rebind, stage_world, restore = SilverfishPrepareNativeGuestSaveView,
        SilverfishRebindNativeGuestSaveView, SilverfishStageNativeGuestWorldStart, SilverfishRestoreNativeGuestSaveView
    local release, refresh, selected = SilverfishReleaseNativeSaveScope,
        SilverfishRefreshNativeTitleSingleplayer, SilverfishSelectedNativeSaveScope
    if type(prepare) ~= "function" or type(rebind) ~= "function" or type(stage_world) ~= "function" or type(restore) ~= "function"
        or type(release) ~= "function" or type(refresh) ~= "function" or type(selected) ~= "function" then return end

    local capture_host = SilverfishCaptureNativeHostGeneration
    local host_captures = {}
    local first_capture_logged = false
    if type(capture_host) == "function" then
        SilverfishCaptureNativeHostGeneration = function(world, controller, pawn, slot, map, typed_inventory)
            local scope = selected()
            local result = table.pack(capture_host(world, controller, pawn, slot, map, typed_inventory))
            local receipt = result[1]
            if not receipt then
                print("[SilverfishCoop test] Native checkpoint refused: " .. tostring(result[2]))
            end
            if scope and selected() == scope and type(receipt) == "table" and receipt.slot == slot
                and receipt.map == map then
                local slots = host_captures[scope] or {}
                local prior = slots[slot]
                slots[slot] = {count = prior and prior.count + 1 or 1, receipt = receipt}
                host_captures[scope] = slots
                if not first_capture_logged then
                    first_capture_logged = true
                    print("[SilverfishCoop test] Native checkpoint returned for scoped slot " .. receipt.slot)
                end
            end
            return table.unpack(result, 1, result.n)
        end
    end

    function SilverfishReadSameProcessHostCapture(id, slot)
        local slots = host_captures[id]
        local capture = slots and slots[slot]
        require_that(selected() == nil and capture, "no matching native host capture for " .. slot)
        local receipt = capture.receipt
        return table.concat({capture.count, receipt.slot, receipt.map, receipt.seed, receipt.pawn}, ":")
    end

    local pending_guest, finished
    local save_type = "BlueprintGeneratedClass " .. save_path
    local crossroads_world = "World /Game/Classes/Maps/Maps_OverWorld/CrossRoads_P.CrossRoads_P"
    local function address(value) return valid(value) and value:GetAddress() or 0 end

    local function fields(world)
        local instance = valid(world) and world.OwningGameInstance
        if not valid(instance) then return end
        local save = instance.SaveSlot_Ref
        return {instance = address(instance), save = address(save), save_object = save,
            save_class = valid(save) and save:GetClass():GetFullName(), slot = text(instance.CurrentSaveSlot),
            autosave = instance.SaveAfterTransition,
            travel = instance.Travel_TimeStep, listed = instance.SaveFileExists}
    end
    local function capture(world)
        local accepted, snapshot = pcall(fields, world)
        return accepted and snapshot or nil
    end


    local host_restores, session_levels = {}, {}
    local restore_host = SilverfishPrepareNativeHostGeneration
    if type(restore_host) == "function" then
        SilverfishPrepareNativeHostGeneration = function(world, controller, slot, carry)
            local id, previous = selected(), capture(world)
            local result = table.pack(restore_host(world, controller, slot, carry))
            local receipt, after = result[1], capture(world)
            if id and id == selected() and type(receipt) == "table" and receipt.slot == slot and previous and after
                and previous.instance == receipt.instance and after.instance == receipt.instance
                and previous.save ~= receipt.save and after.save == receipt.save and after.autosave == false then
                local slots = host_restores[id] or {}
                local prior = slots[slot]
                slots[slot] = {count = prior and prior.count + 1 or 1, receipt = receipt}
                host_restores[id] = slots
            end
            return table.unpack(result, 1, result.n)
        end
    end

    function SilverfishReadSameProcessHostRestore(world, controller, id, slot)
        local slots = host_restores[id]
        local staged = slots and slots[slot]
        local restored = staged and staged.receipt
        local current = capture(world)
        local pawn = valid(controller) and controller.Pawn
        require_that(selected() == id and restored and current and current.instance == restored.instance
            and current.save == restored.save and current.autosave == false and valid(pawn)
            and pawn:HasAuthority() and address(pawn.Save) == restored.save,
            "no matching native host restore for " .. slot)
        return table.concat({staged.count, restored.slot, restored.seed, restored.backpack_count,
            restored.equipment_count, pawn:GetFullName()}, ":")
    end

    local open_level = SilverfishOpenNativeSessionLevel
    if type(open_level) == "function" then
        SilverfishOpenNativeSessionLevel = function(controller, destination, options, port)
            local id = selected()
            local world = valid(controller) and controller:GetWorld()
            local source = valid(world) and world:GetFullName():match("^World ([^%.]+)%.")
            local result = table.pack(open_level(controller, destination, options, port))
            if result[1] == true and id and source then
                local guest_port = options == "" and destination:match("^127%.0%.0%.1:(%d+)$")
                local kind = options == "listen" and "listen" or guest_port and "join"
                    or destination == "/Game/Classes/Maps/MainMenu_P" and "leave"
                if kind then
                    local key = table.concat({kind, source, guest_port and "loopback" or destination}, ":")
                    local paths = session_levels[id] or {}
                    local prior = paths[key]
                    paths[key] = {count = prior and prior.count + 1 or 1, port = port or guest_port or "-"}
                    session_levels[id] = paths
                end
            end
            return table.unpack(result, 1, result.n)
        end
    end

    function SilverfishReadSameProcessSessionLevel(id, kind, source, destination)
        local paths = session_levels[id]
        local route = paths and paths[table.concat({kind, source, destination}, ":")]
        local current = selected()
        require_that((current == nil or current == id) and route,
            "no matching native session travel from " .. source .. " to " .. destination)
        return table.concat({route.count, route.port}, ":")
    end

    local function references(world, save_address)
        local accepted, matches = pcall(function()
            local objects = world.OwningGameInstance.ReferencedObjects
            local count = objects and math.tointeger(objects:GetArrayNum())
            if not count or count < 0 or count > 8192 then return end
            local found = 0
            for index = 1, count do
                if address(objects[index]) == save_address then found = found + 1 end
            end
            return found
        end)
        return accepted and matches or nil
    end

    local resident_guests = {}
    local function resident_guest(id)
        local guest = resident_guests[id]
        if not guest then
            guest = {begins = {}, returns = 0, covered_returns = 0, selects = 0, releases = 0}
            resident_guests[id] = guest
        end
        return guest
    end

    local function resident_world()
        local viewport = FindFirstOf("GameViewportClient")
        return valid(viewport) and viewport.World
    end

    local take_resident = SilverfishTakeNativeResidentLifecycle
    if type(take_resident) == "function" then
        SilverfishTakeNativeResidentLifecycle = function()
            local receipt = take_resident()
            if type(receipt) ~= "table" or type(receipt.scope) ~= "string" then return receipt end
            local id = receipt.scope
            local guest = resident_guest(id)
            local world = resident_world()
            local current = valid(world) and capture(world)
            if receipt.kind == "selected" then
                guest.selects = guest.selects + 1
                guest.active = {previous = current, bound = {}, one_view = true}
            elseif receipt.kind == "joined" and guest.active then
                local active = guest.active
                local proof = guest.begins[receipt.map]
                local view, instance = address(receipt.save), address(receipt.instance)
                active.view = active.view or view
                active.instance = active.instance or instance
                active.one_view = active.one_view and active.view == view and active.instance == instance
                local prior_save = active.previous and active.previous.save
                local staged = view ~= 0 and instance ~= 0 and current and current.instance == instance
                    and current.save == view and current.slot == "SFCoopGuest_" .. id and current.save_class == save_type
                    and current.autosave == false and selected() == id and references(world, view) == 1
                guest.begins[receipt.map] = {count = proof and proof.count + 1 or 1, session = receipt.session,
                    visit = receipt.visit, port = receipt.port, staged = staged,
                    same_save = active.one_view and prior_save and prior_save ~= 0 and prior_save ~= view,
                    world_start = receipt.seed ~= nil and receipt.milliseconds ~= nil,
                    exact_ack = receipt.message == "client travel requested" and (not proof or proof.exact_ack)}
            elseif receipt.kind == "returning" then
                guest.returns = guest.returns + 1
                if receipt.covered then guest.covered_returns = guest.covered_returns + 1 end
            elseif receipt.kind == "released" then
                guest.releases = guest.releases + 1
                local active = guest.active
                local previous = active and active.previous
                guest.finished = active
                guest.active = nil
                if active then
                    active.solo_restored = selected() == nil and current and previous
                        and current.instance == previous.instance and current.save ~= 0 and current.save ~= active.view
                        and current.save_class == save_type and current.slot == "" and current.listed == true
                    active.autosave_restored = current and previous and current.autosave == previous.autosave
                    active.travel_restored = current and previous and current.travel == previous.travel
                    active.reference_released = active.view and references(world, active.view) == 0
                end
            end
            return receipt
        end
    end

    function SilverfishForceSameProcessGuestTitle(world, controller, id)
        require_that(selected() == id and valid(world) and valid(controller) and controller:GetWorld():GetAddress() == world:GetAddress(),
            "force the guest title only from its private stock world")
        local statics = StaticFindObject(statics_path)
        require_that(valid(statics), "stock guest title travel is unavailable")
        statics:OpenLevel(controller, FName("/Game/Classes/Maps/MainMenu_P"), true, "")
        return "stock guest title departure requested"
    end

    function SilverfishReadSameProcessResidentGuest(id, operation, map)
        local guest = resident_guests[id]
        local current = selected()
        require_that(guest and (current == id or current == nil), "no matching resident guest owner")
        if operation == "begin" then
            local call = guest.begins[map]
            require_that(call, "no native resident guest join for " .. map)
            return table.concat({call.count, call.session, call.visit, call.port,
                call.staged and "1" or "0", call.same_save and "1" or "0", call.world_start and "1" or "0",
                call.exact_ack and "1" or "0"}, ":")
        elseif operation == "return" then
            return tostring(guest.returns)
        elseif operation == "covered-return" then
            return tostring(guest.covered_returns)
        elseif operation == "select" then
            return tostring(guest.selects)
        elseif operation == "finish" then
            return tostring(guest.releases)
        elseif operation == "stock-view" then
            local finished = guest.finished
            require_that(current == nil and finished, "no released resident guest stock view")
            local function bit(value) return value and "1" or "0" end
            return table.concat({bit(finished.one_view), bit(finished.bound[destination_world]), bit(finished.bound[crossroads_world]),
                bit(finished.solo_restored), bit(finished.autosave_restored), bit(finished.travel_restored),
                bit(finished.reference_released)}, ":")
        end
        error("unknown resident guest owner operation", 0)
    end

    SilverfishPrepareNativeGuestSaveView = function(world, id)
        local first = not pending_guest or pending_guest.id ~= id
        local before = first and capture(world)
        local result = table.pack(pcall(prepare, world, id))
        local ok, view, receipt = result[1], result[2], result[3]
        local installed = ok and valid(view)
        if not installed or type(receipt) ~= "boolean" then
            local outcome = not ok and "threw" or installed and "invalid_allocation_receipt" or "declined"
            local reason = receipt
            if not ok then reason = view end
            save_lifecycle_failure("prepare", {{"scope", id}, {"result", outcome}, {"reason", reason},
                {"prior_save_class", before and before.save_class}})
        end
        if not ok then error(view, 0) end
        if not installed then return table.unpack(result, 2, result.n) end

        -- The native receipt distinguishes actual factory allocation from reuse.
        -- A Lua hook on the reflected stock factory also intercepts its return value.
        local allocations = receipt == true and 1 or 0

        local world_address, view_address = address(world), address(view)
        if first then
            local after = capture(world)
            pending_guest = {id = id, before = before, isolated = after, world = world_address, view = view_address,
                allocations = allocations, preparations = 1, rebindings = 0, same_view = true,
                allocated_in_title = world:GetFullName() == stock_world and allocations == 1,
                retained_at_title = references(world, view_address) == 1,
                solo_distinct = before and before.save ~= 0 and before.save_class == save_type
                    and before.save ~= view_address,
                installed = before and after and before.instance == after.instance and before.save ~= after.save
                    and after.save == view_address and after.save_class == save_type
                    and after.slot == "SFCoopGuest_" .. id and after.autosave == false and selected() == id}
        else
            local guest = pending_guest
            guest.allocations, guest.preparations = guest.allocations + allocations, guest.preparations + 1
            guest.same_view = guest.same_view and receipt == false and guest.view == view_address
        end
        return table.unpack(result, 2, result.n)
    end

    SilverfishRebindNativeGuestSaveView = function(world, id, pawn_address, controller_address, save_address)
        local accepted, reason = rebind(world, id, pawn_address, controller_address, save_address)
        if accepted ~= true then return accepted, reason end
        local resident = resident_guests[id]
        local active = resident and resident.active
        if active and active.view then
            local name = world:GetFullName()
            local existing = active.bound[name]
            if not existing or existing.world ~= address(world) then
                local after = capture(world)
                local controller = world.OwningGameInstance.LocalPlayers[1].PlayerController
                local pawn = valid(controller) and controller.Pawn
                local ok = after and selected() == id and after.instance == active.instance and after.save == active.view
                    and after.slot == "SFCoopGuest_" .. id and after.autosave == false and address(controller) == controller_address
                    and address(pawn) == pawn_address and address(pawn.Save) == active.view and save_address == active.view
                    and references(world, active.view) == 1
                active.bound[name] = ok and {world = address(world)} or nil
            end
        end
        if not pending_guest or pending_guest.id ~= id then return accepted, reason end
        local guest = pending_guest
        guest.rebindings = guest.rebindings + 1
        local world_address = address(world)
        if guest.world == world_address then return accepted end

        guest.world = world_address
        local after = capture(world)
        local controller = world.OwningGameInstance.LocalPlayers[1].PlayerController
        local pawn = valid(controller) and controller.Pawn
        local installed = after and guest.isolated and after.instance == guest.isolated.instance
            and after.save == guest.view and after.save_class == save_type and after.slot == guest.isolated.slot
            and after.autosave == false and selected() == id
            and address(controller) == controller_address and address(pawn) == pawn_address
            and address(pawn.Save) == save_address and save_address == guest.view
        guest.same_view = guest.same_view and installed
        local name = world:GetFullName()
        if installed and name == destination_world then
            guest.observatory, guest.retained_in_observatory = world_address, references(world, guest.view) == 1
        end
        if installed and name == crossroads_world then
            guest.crossroads, guest.retained_in_crossroads = world_address, references(world, guest.view) == 1
        end
        return accepted
    end

    SilverfishStageNativeGuestWorldStart = function(world, controller, save, id, ...)
        local accepted, previous = stage_world(world, controller, save, id, ...)
        if accepted == "applied" and pending_guest and pending_guest.id == id and pending_guest.travel_before == nil then
            pending_guest.travel_before = previous
        end
        return accepted, previous
    end

    SilverfishRestoreNativeGuestSaveView = function(world, id)
        local guest = pending_guest and pending_guest.id == id and pending_guest
        local first = guest and not guest.restore
        local before, route = first and capture(world), first and selected()
        local retained = first and references(world, guest.view)
        local result = table.pack(restore(world, id))
        if result[1] ~= true then
            save_lifecycle_failure("restore", {{"scope", id}, {"reason", result[2]},
                {"retained", retained}, {"pending_guest", guest ~= nil}, {"private_route", route == id}})
        end
        if first and result[1] == true then
            local after = capture(world)
            local original = guest.before and guest.before.save_object
            local known, original_address = pcall(address, original)
            guest.restore = {route = route == id and selected() == id, before = before, after = after,
                original_save = known and original_address or 0,
                released_reference = retained == 1 and references(world, guest.view) == 0}
        end
        return table.unpack(result, 1, result.n)
    end

    SilverfishReleaseNativeSaveScope = function(id)
        local route = selected()
        local accepted = release(id)
        if accepted == true then
            finished = {id = id, guest = pending_guest and pending_guest.id == id and pending_guest or nil,
                released = route == id and selected() == nil}
            pending_guest = nil
        end
        return accepted
    end

    SilverfishRefreshNativeTitleSingleplayer = function(world, controller)
        local route = selected()
        local accepted, reason = refresh(world, controller)
        if finished and not finished.continued then
            local after = capture(world)
            finished.continued = {accepted = accepted == true and route == nil and selected() == nil,
                cached = after and after.slot == "" and after.listed == true and after.save ~= 0
                    and after.save_class == save_type}
        end
        return accepted, reason
    end

    function SilverfishReadSameProcessSaveLifecycle(world, id)
        require_that(selected() == nil and finished and finished.id == id and finished.continued,
            "no matching completed native save lifecycle")
        local guest = finished.guest
        local slot, autosave, save, travel = false, false, false, false
        local restored_save, restored_slot, restored_travel = false, false, false
        if guest and guest.installed and guest.restore and guest.restore.route then
            local before, after = guest.restore.before, guest.restore.after
            if before and after and guest.before.instance == before.instance and before.instance == after.instance then
                local old, isolated = guest.before, guest.isolated
                local expected_slot = before.slot == isolated.slot and old.slot or before.slot
                local expected_save = before.save == isolated.save and guest.restore.original_save or before.save
                local expected_travel = before.travel == 0 and guest.travel_before or before.travel
                slot, autosave, save = after.slot == expected_slot, after.autosave == old.autosave,
                    after.save == expected_save
                travel = type(expected_travel) == "number" and after.travel == expected_travel
                restored_save = save and before.save == isolated.save and after.save == old.save and old.save ~= 0
                restored_slot = slot and before.slot == isolated.slot and before.slot ~= after.slot
                restored_travel = travel and before.travel == 0 and after.travel ~= 0
            end
        end
        local stale = restore(world, id) ~= true and release(id) ~= true and prepare(world, id) == nil
            and rebind(world, id) ~= true and selected() == nil
        local function bit(value) return value and "1" or "0" end
        return table.concat({guest and "guest" or "host", bit(guest and guest.installed),
            bit(guest and guest.restore and guest.restore.route), bit(save), bit(slot), bit(autosave), bit(travel),
            bit(guest and guest.travel_before ~= nil), bit(restored_save), bit(restored_slot), bit(restored_travel),
            bit(finished.released), bit(finished.continued.accepted),
            bit(finished.continued.cached), bit(stale), bit(guest and guest.allocated_in_title),
            bit(guest and guest.solo_distinct), bit(guest and guest.same_view),
            bit(guest and guest.observatory and guest.crossroads and guest.observatory ~= guest.crossroads),
            bit(guest and guest.retained_at_title and guest.retained_in_observatory and guest.retained_in_crossroads),
            bit(guest and guest.restore and guest.restore.released_reference),
            tostring(guest and guest.allocations or 0), tostring(guest and guest.preparations or 0),
            tostring(guest and guest.rebindings or 0)}, ":")
    end
end

if grouped then
    local lua_guest_commands = {}

    function SilverfishRecordSameProcessLuaGuestCommand(fields, scope)
        local command = fields[2]
        local operation, owner
        if command == "native-save-scope-select" or command == "native-resident-guest-select" then
            operation, owner = "select", fields[3]
        elseif command == "native-save-scope-release" or command == "native-resident-guest-release" then
            operation, owner = "release", fields[3]
        elseif command == "native-resident-guest-join" then
            operation, owner = "join", fields[3]
        elseif command == "join" and #fields >= 6 then
            operation, owner = "join", scope
        elseif command == "native-resident-guest-return" then
            operation, owner = "return", fields[3]
        elseif command == "leave" then
            operation, owner = "return", scope
        end
        if not operation or type(owner) ~= "string" or #owner ~= 32 or not owner:match("^[0-9a-f]+$") then return end
        local counts = lua_guest_commands[owner] or {}
        counts[operation] = (counts[operation] or 0) + 1
        lua_guest_commands[owner] = counts
    end

    function SilverfishReadSameProcessLuaGuestCommands(id)
        local counts = lua_guest_commands[id] or {}
        return table.concat({counts.select or 0, counts.join or 0, counts["return"] or 0, counts.release or 0}, ":")
    end

    function SilverfishRecordSameProcessSaveCommandFailure(command, id, map, phase, message)
        local kind = command == "join" and "join-command"
            or command == "native-save-scope-release" and "release-command"
        if command == "native-host-save-capture" or command == "native-host-save-capture-typed" then
            kind = "host-capture-command"
        end
        if kind then
            save_lifecycle_failure(kind, {{"id", id}, {"map", map}, {"phase", phase}, {"message", message}})
        end
    end

    install_lifecycle_witness()
    function SilverfishStartSameProcessSaveProof(request, first, second, expected_profile)
        local function token(value)
            return type(value) == "string" and #value == 32 and value:match("^[0-9a-f]+$") and value:find("[1-9a-f]")
        end
        require_that(root == nil and token(request) and token(first) and token(second) and first ~= second
            and type(expected_profile) == "string" and expected_profile:match("^%a:[/\\\\]"),
            "invalid private native save proof request")
        require_that(type(SilverfishSelectedNativeSaveScope) == "function"
            and type(SilverfishSelectNativeSaveScope) == "function" and type(SilverfishReleaseNativeSaveScope) == "function"
            and not save_scope.selected(), "native save routing is unavailable")
        assert_native_scope(nil)
        root, profile, scope_id, other_id = mailbox .. "/same-save-" .. request, expected_profile, first, second
        coop_profile, other_profile = profile .. "/SilverfishCoop/" .. first, profile .. "/SilverfishCoop/" .. second
        slot = "SFSaveCanary_" .. request
        LoopInGameThreadWithDelay(75, tick)
        return "armed native stock save proof"
    end
else
    LoopInGameThreadWithDelay(75, tick)
end

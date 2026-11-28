local scope = {}

local active
local registered = {}
local statics = "/Script/Engine.GameplayStatics:"
local async = "/Script/Engine.AsyncActionHandleSaveGame:"
local find_files = "/Script/BlueprintFileUtils.BlueprintFileUtilsBPLibrary:FindFiles"
local save_class = "/Game/Classes/Global/SaveGame_BP.SaveGame_BP_C"
local instance_class = "/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C"
local max_ms = 922337203685477

local function text(value)
    return type(value) == "userdata" and value:ToString() or value
end

local function normalized(path)
    return (path:gsub("\\", "/"):gsub("//+", "/"):gsub("/+$", ""):lower())
end

local function valid(object)
    return object ~= nil and object ~= false and object:IsValid()
end

local function same(first, second)
    return valid(first) and valid(second) and first:GetAddress() == second:GetAddress()
end

local function prepare_native_guest(world)
    local prepare = SilverfishPrepareNativeGuestSaveView
    local save, result
    if type(prepare) == "function" then save, result = prepare(world, active.id) end
    if not valid(save) then
        error(type(result) == "string" and result or "The game did not retain the isolated co-op guest view", 0)
    end
    local guest = active.guest
    if guest then
        if not same(guest.save, save) then error("The isolated co-op guest view changed identity", 0) end
    else
        active.guest = {instance = world.OwningGameInstance, save = save, slot = "SFCoopGuest_" .. active.id}
    end
end

local function install_guest(guest)
    local instance = guest.instance
    instance.SaveSlot_Ref = guest.save
    instance.CurrentSaveSlot = guest.slot
    instance.SaveAfterTransition = false
    if not same(instance.SaveSlot_Ref, guest.save) or text(instance.CurrentSaveSlot) ~= guest.slot
        or instance.SaveAfterTransition ~= false then
        error("The game did not retain the isolated co-op guest view", 0)
    end
end

function scope.prepare_guest(state)
    if not active or not valid(state.world) or state.listening and not state.server then
        error("The guest save view requires a private co-op scope", 0)
    end
    if active.native then
        prepare_native_guest(state.world)
        return
    end
    local instance = state.world.OwningGameInstance
    local class, api = StaticFindObject(save_class), StaticFindObject("/Script/Engine.Default__GameplayStatics")
    if not valid(instance) or not same(instance:GetClass(), StaticFindObject(instance_class))
        or not valid(class) or not valid(api) then
        error("The guest save view requires the stock game instance", 0)
    end
    if active.guest and not same(active.guest.instance, instance) then
        error("The game instance changed during the co-op guest session", 0)
    end
    if not active.guest then
        local save = api:CreateSaveGameObject(class)
        if not valid(save) or not same(save:GetClass(), class) or same(save, instance.SaveSlot_Ref) then
            error("The game could not allocate the isolated co-op guest view", 0)
        end
        active.guest = {instance = instance, save = save, slot = "SFCoopGuest_" .. active.id,
            previous_save = instance.SaveSlot_Ref, previous_slot = text(instance.CurrentSaveSlot),
            previous_autosave = instance.SaveAfterTransition}
    end
    install_guest(active.guest)
end

local function bounded_integer(value, low, high)
    local integer = type(value) == "string" and #value <= 16 and value:match("^%-?%d+$") and math.tointeger(tonumber(value))
    return integer and integer >= low and integer <= high and integer or nil
end

function scope.prepare_guest_world(state, phase, session, visit, map, seed_text, time_text, static_text)
    local guest = active and active.guest
    if guest then guest.world_start = nil end
    if seed_text == nil and time_text == nil then return end
    local seed = bounded_integer(seed_text, -2147483648, 2147483647)
    local milliseconds = bounded_integer(time_text, 1, max_ms)
    local static_seed = static_text == "-" and "-" or bounded_integer(static_text, -2147483648, 2147483647)
    if static_text ~= nil and static_seed == nil then error("Invalid host static world seed", 0) end
    if not seed or not milliseconds or not guest or not active.native or phase ~= "ready"
        or state.listening or state.server then return end
    local stage = SilverfishStageNativeGuestWorldStart
    if type(stage) ~= "function" then error("The private guest world start is unavailable", 0) end
    local result = stage(state.world, state.controller, guest.save, active.id, session, visit, map, seed,
        milliseconds, static_seed)
    if result ~= "applied" then error(result or "The private guest world start was refused", 0) end
    guest.world_start = {session = session, visit = visit, map = map, seed = seed,
        milliseconds = milliseconds, static_seed = static_seed}
end

function scope.begin_resident_guest(state, phase, port, session, visit, map, seed, milliseconds, static_seed)
    local begin = SilverfishBeginNativeResidentGuest
    if not active or not active.native or type(begin) ~= "function" then
        error("The native co-op guest join is unavailable", 0)
    end
    scope.prepare_guest(state)
    scope.prepare_guest_world(state, phase, session, visit, map, seed, milliseconds, static_seed)
    local guest = active.guest
    local accepted, reason = begin(state.world, state.controller, guest.save, active.id, session, visit, map, port,
        guest.world_start ~= nil)
    if accepted ~= true then error(reason or "The native co-op guest join was refused", 0) end
    guest.resident, guest.map = true, map
end

function scope.return_resident_guest(state)
    local guest = active and active.guest
    if not guest or not guest.resident then return false end
    local leave = SilverfishReturnNativeResidentGuest
    if type(leave) ~= "function" then error("The native co-op guest return is unavailable", 0) end
    local accepted, reason = leave(state.world, state.controller, active.id)
    if accepted ~= true then error(reason or "The native co-op guest return was refused", 0) end
    return true
end

function scope.observe_resident_lifecycle(receipt)
    local id, kind = receipt.scope, receipt.kind
    if not id or (active and (not active.native or active.id ~= id)) then
        error("The observed co-op save scope did not match", 0)
    end
    if kind == "selected" then
        active = active or {id = id, native = true}
    elseif kind == "released" then
        active = nil
    elseif kind == "joined" then
        if not active or not valid(receipt.instance) or not valid(receipt.save) then
            error("The observed co-op guest save was unavailable", 0)
        end
        local guest = active.guest
        if guest and (not same(guest.instance, receipt.instance) or not same(guest.save, receipt.save)) then
            error("The isolated co-op guest view changed identity", 0)
        end
        guest = guest or {instance = receipt.instance, save = receipt.save, slot = "SFCoopGuest_" .. id}
        guest.resident, guest.map = true, receipt.map
        guest.world_start = receipt.seed ~= nil and {session = receipt.session, visit = receipt.visit, map = receipt.map,
            seed = receipt.seed, milliseconds = receipt.milliseconds, static_seed = receipt.static_seed} or nil
        active.guest = guest
    elseif kind ~= "returning" then
        error("Unknown co-op guest lifecycle observation", 0)
    end
end

function scope.resident_return_presentation(state, id, at_title)
    if type(id) ~= "string" or #id ~= 32 or not id:match("^[a-f0-9]+$") or not id:find("[1-9a-f]") then return end
    local selected = scope.selected()
    if not active then
        if at_title and (not selected or selected == id) then return "empty" end
        return
    end
    if not active.native or active.id ~= id or selected ~= id then return end
    local guest = active.guest
    if not guest then
        if at_title then return "empty" end
        return
    end
    if not guest.resident or not valid(guest.save) or not valid(state.world)
        or not same(state.world.OwningGameInstance, guest.instance) then return end
    if at_title then return "title" end
    if state.map == guest.map then return "world" end
end

function scope.resident_guest_at_title(state)
    local guest = active and active.native and active.guest
    return guest and guest.resident and valid(guest.save) and scope.selected() == active.id
        and not state.listening and state.server == false and valid(state.world)
        and same(state.world.OwningGameInstance, guest.instance)
end

function scope.guest_world_start_row(state, phase, status_row)
    local guest = active and active.guest
    local start = guest and guest.world_start
    if not start or not valid(state.world) or not same(state.world.OwningGameInstance, guest.instance)
        or (phase ~= "joining" and (phase ~= "connected" or state.map ~= start.map)) then return end
    if start.static_seed ~= nil then
        return status_row("native-guest-world-start", start.session, start.visit, start.map,
            start.seed, start.milliseconds, start.static_seed)
    end
    return status_row("native-guest-world-start", start.session, start.visit, start.map, start.seed, start.milliseconds)
end

function scope.bind_guest(state, phase)
    if not active or not active.guest or phase ~= "connected" or state.server ~= true then return end
    local guest = active.guest
    local pawn = state.local_pawn and state.local_pawn.pawn
    if active.native then
        if not pawn or not state.controller then return end
        local rebind = SilverfishRebindNativeGuestSaveView
        if type(rebind) ~= "function" then error("The game did not retain the isolated co-op guest view", 0) end
        local accepted, reason = rebind(state.world, active.id, pawn:GetAddress(), state.controller:GetAddress(),
            guest.save:GetAddress())
        if reason == "guest_arrival_pawn" then return end
        if accepted ~= true then error(reason or "The game did not retain the isolated co-op guest view", 0) end
        return guest.save, pawn, active.id
    end
    if not valid(state.world) or not same(state.world.OwningGameInstance, guest.instance) then return end
    if not valid(pawn) or pawn:HasAuthority() or not pawn:IsLocallyControlled()
        or not same(pawn:GetWorld(), state.world) or not same(pawn.Controller, state.controller) then return end
    if not same(guest.instance.SaveSlot_Ref, guest.save) or text(guest.instance.CurrentSaveSlot) ~= guest.slot
        or guest.instance.SaveAfterTransition ~= false then
        install_guest(guest)
    end
    if not same(pawn.Save, guest.save) then
        pawn.Save = guest.save
        if not same(pawn.Save, guest.save) then error("The local co-op pawn did not adopt its view", 0) end
    end
    return guest.save, pawn, active.id
end

function scope.personal_flags(save)
    if not valid(save) or not save.Flags then return end
    local flags = save.Flags
    local fatigue, intox, sickness = FName("Player_Fatigue"), FName("Player_Intox"), FName("Sickness")
    return flags:Contains(fatigue) and flags:Find(fatigue):get() or 0,
        flags:Contains(intox) and flags:Find(intox):get() or 0,
        flags:Contains(sickness) and flags:Find(sickness):get() or 0
end

function scope.guest_vitals_save(state, phase)
    local guest = active and active.guest
    local pawn = state.local_pawn and state.local_pawn.pawn
    if phase == "connected" and state.server and guest and valid(state.world) and valid(pawn)
        and same(state.world.OwningGameInstance, guest.instance) and same(guest.instance.SaveSlot_Ref, guest.save)
        and same(pawn.Save, guest.save) then
        return guest.save
    end
end

function scope.vitals_for_status(details, save)
    if type(SilverfishReadBoundNativeVitals) == "function" then
        local health, regen, food, stim, rads, fatigue, intox, sickness =
            SilverfishReadBoundNativeVitals(details.name, details.pawn:GetAddress(), save:GetAddress())
        if type(health) == "number" then return health, food, regen, stim, fatigue, intox, sickness, rads end
    end
    local fatigue, intox, sickness = scope.personal_flags(save)
    return save.PlayerHealth, save.PlayerFood, save.PlayerRegen, save.PlayerStim, fatigue, intox, sickness, save.PlayerRads
end

local function route(parameter)
    if not active then return end
    local slot = text(parameter:get())
    if type(slot) ~= "string" or slot:lower() == "config" then return end

    -- A slot is a filename. Refuse paths and Windows filename metacharacters
    -- without passing the original string to the save system.
    if slot == "" or slot == "." or slot == ".." or slot:find('[/\\:%c<>|?*"]') then
        slot = "|InvalidSaveSlot"
    end
    parameter:set(active.prefix .. "/" .. slot)
end

local function route_directory(_, parameter)
    if not active then return end
    local value = text(parameter:get())
    if type(value) == "string" and active.roots[normalized(value)] then
        parameter:set(active.directory .. "/")
    end
end

local hooks = {
    [statics .. "SaveGameToSlot"] = function(_, _, slot) route(slot) end,
    [statics .. "LoadGameFromSlot"] = function(_, slot) route(slot) end,
    [statics .. "DoesSaveGameExist"] = function(_, slot) route(slot) end,
    [statics .. "DeleteGameInSlot"] = function(_, slot) route(slot) end,
    [async .. "AsyncLoadGameFromSlot"] = function(_, _, slot) route(slot) end,
    [async .. "AsyncSaveGameToSlot"] = function(_, _, _, slot) route(slot) end,
    [find_files] = route_directory,
}

local function install()
    for path, callback in pairs(hooks) do
        if not registered[path] then
            local target = StaticFindObject(path)
            if not target or not target:IsValid() then error("Stock co-op save routing is unavailable", 0) end
            RegisterHook(path, callback)
            registered[path] = true
        end
    end
end

function scope.select(id)
    if type(SilverfishSelectNativeSaveScope) == "function" then
        local result = SilverfishSelectNativeSaveScope(id)
        if result ~= "selected" then error(result or "Stock co-op save routing is unavailable", 0) end
        active = {id = id, native = true}
        return
    end
    if os.getenv("SILVERFISH_COOP_INSTALLED_TITLE") == "1" then error("Stock co-op save routing is unavailable", 0) end

    -- Preserve the file-based developer stage that runs without the native add-on.
    if type(id) ~= "string" or #id ~= 32 or not id:match("^[a-f0-9]+$") or not id:find("[1-9a-f]") then
        error("Expected a co-op save scope ID", 0)
    end
    if active then error("Release the current co-op save scope first", 0) end
    local system = StaticFindObject("/Script/Engine.Default__KismetSystemLibrary")
    local paths = StaticFindObject("/Script/Engine.Default__BlueprintPathsLibrary")
    if not system or not system:IsValid() or not paths or not paths:IsValid() then
        error("The game save directory is unavailable", 0)
    end
    local saved = text(system:GetProjectSavedDirectory())
    if type(saved) ~= "string" or saved == "" or saved:find("%c") then
        error("The game save directory is unavailable", 0)
    end
    local raw_root = saved:gsub("[/\\]+$", "") .. "/SaveGames"
    local root = text(paths:ConvertRelativePathToFull(raw_root, ""))
    if type(root) ~= "string" or not root:match("^%a:[/\\]") or root:find("%c") then
        error("The game save directory is unavailable", 0)
    end
    local prefix = "SilverfishCoop/" .. id
    local directory = root .. "/" .. prefix
    if paths:DirectoryExists(directory) ~= true then
        error("The private co-op save directory is unavailable", 0)
    end
    install()
    active = {id = id, prefix = prefix, directory = directory,
              roots = {[normalized(raw_root)] = true, [normalized(root)] = true}}
end

function scope.release(id, world, controller)
    if not active or active.id ~= id or (active.native and SilverfishSelectedNativeSaveScope() ~= id) then
        error("The co-op save scope did not match", 0)
    end
    local guest = active.guest
    if active.native then
        if guest and guest.resident then
            local finish = SilverfishFinishNativeResidentGuest
            if type(finish) ~= "function" then error("The native co-op guest release is unavailable", 0) end
            local accepted, reason = finish(world, controller, id)
            if accepted ~= true then error(reason or "The native co-op guest release was refused", 0) end
            guest.resident = nil
        end
        if guest or valid(world) then
            local restored, reason = SilverfishRestoreNativeGuestSaveView(world, id)
            if restored ~= true then error(reason or "The isolated co-op guest view could not be restored", 0) end
        end
    elseif guest and valid(guest.instance) then
        local instance = guest.instance
        if same(instance.SaveSlot_Ref, guest.save) then
            instance.SaveSlot_Ref = valid(guest.previous_save) and guest.previous_save or nil
        end
        if text(instance.CurrentSaveSlot) == guest.slot then instance.CurrentSaveSlot = guest.previous_slot end
        instance.SaveAfterTransition = guest.previous_autosave
    end
    if active.native and SilverfishReleaseNativeSaveScope(id) ~= true then
        error("The co-op save scope did not match", 0)
    end
    active = nil
end

function scope.selected()
    if type(SilverfishSelectedNativeSaveScope) == "function" then return SilverfishSelectedNativeSaveScope() end
    return active and active.id
end

return scope

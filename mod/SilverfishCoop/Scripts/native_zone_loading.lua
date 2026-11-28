local loading = {}
local world_path = require("world_path")
local routes = require("zone_maps")
local fade_class = "/Game/Classes/GUI/FadeToBlack_Widget.FadeToBlack_Widget_C"
local transition_sound = "/Game/Assets/Sounds/UI_Sounds/sw_UI_GameStart.sw_UI_GameStart"
local widgets = "/Script/UMG.Default__WidgetBlueprintLibrary"
local gameplay_statics = "/Script/Engine.Default__GameplayStatics"
local level_class = "/Game/Classes/Actors/LevelControler_BP.LevelControler_BP_C"
local controller_class = "/Game/Classes/Player/PlayerControler_FP.PlayerControler_FP_C"
local pawn_class = "/Game/Classes/Player/Player_FP.Player_FP_C"
local current, last_cue
local load_hook_registered = false
local seats = {hosting = "host", connected = "guest", disconnected = "guest",
    joining = "guest", leaving = "guest", ready = "guest"}

local function valid(object)
    return object and object:IsValid()
end

local function same(first, second)
    return valid(first) and valid(second) and first:GetAddress() == second:GetAddress()
end

local function asset(path)
    local object = StaticFindObject(path)
    if not valid(object) then
        LoadAsset(path)
        object = StaticFindObject(path)
    end
    return object
end

local function finish_loading(state, phase, checking_cover)
    local route = routes[state.map]
    local mounted = route and route.mounted
    local guest = phase == "connected" and state.server == true
    local host = mounted and phase == "hosting" and state.server == false
    if not (guest or host) or not state.listening or not valid(state.world) then return end
    local controller = state.controller
    if not valid(controller) then return end
    local pending = controller.Loading
    if pending ~= true and (pending ~= false or not checking_cover) then return end
    local pawn = state.local_pawn and state.local_pawn.pawn
    if not valid(pawn)
        or not same(controller:GetClass(), StaticFindObject(controller_class))
        or not same(pawn:GetClass(), StaticFindObject(pawn_class))
        or not controller:IsLocalController() or not pawn:IsLocallyControlled() or pawn:HasAuthority() ~= (not guest)
        or not same(controller.Pawn, pawn) or not same(pawn.Controller, controller)
        or not same(controller:GetWorld(), state.world) or not same(pawn:GetWorld(), state.world) then return end
    local driver, instance = state.world.NetDriver, state.world.OwningGameInstance
    if not valid(driver) or not same(driver.World, state.world) or not valid(instance) then return end
    local server = driver.ServerConnection
    if guest and (not valid(server) or not same(server.Driver, driver)) or host and valid(server) then return end
    if pending == false then return true end
    local class = StaticFindObject(level_class)
    local has_level_controller = false
    for _, level in ipairs(valid(class) and FindAllOf("LevelControler_BP_C") or {}) do
        if valid(level) and not level:IsActorBeingDestroyed() and same(level:GetClass(), class)
            and same(level:GetOuter(), state.world.PersistentLevel) and same(level:GetWorld(), state.world) then
            has_level_controller = true
            if guest and same(level["As Game Instance FP"], instance) then
                -- The guest controller may arrive after the stock level callback.
                controller.Loading = false
                return controller.Loading == false
            end
        end
    end
    -- A mounted map can use the stock player and save classes without placing
    -- a level controller. The active listen visit and adopted save qualify it.
    if mounted and not has_level_controller and same(pawn.Save, instance.SaveSlot_Ref) then
        controller.Loading = false
        return controller.Loading == false
    end
end

local function widget_in_world(cover, world)
    if not valid(world) or cover.world ~= world:GetAddress() or not same(world, cover.widget_world) then return false end
    local instance = world.OwningGameInstance
    return valid(instance) and instance:GetAddress() == cover.instance
end

local function remove(cover, world)
    if not cover then return end
    local widget = cover.widget
    local owned = widget_in_world(cover, world)
    cover.widget, cover.widget_world, cover.world, cover.shown = nil, nil, nil, false
    -- Unreal removes source-world widgets during travel. Only call the widget
    -- when its owning world is still the live world supplied by the caller.
    if owned and valid(widget) then pcall(function() widget:RemoveFromParent() end) end
end

function loading.clear(destination, world)
    if not current or destination and destination ~= current.destination then return false end
    local previous = current
    current = nil
    remove(previous, world)
    return true
end

local function active_cover(world)
    if current and os.time() >= current.expires then
        loading.clear(nil, world)
    end
    return current
end

local function mount(cover, world, controller)
    if not valid(world) then return end
    local instance = world.OwningGameInstance
    if not valid(instance) or instance:GetAddress() ~= cover.instance then return end
    local address = world:GetAddress()
    if widget_in_world(cover, world) and valid(cover.widget) and cover.widget:IsInViewport() then return end
    remove(cover, world)
    local api, class = StaticFindObject(widgets), asset(fade_class)
    if not valid(api) or not valid(class) then return end
    if not valid(controller) or not controller:IsLocalController() or not same(controller:GetWorld(), world) then
        local statics = StaticFindObject(gameplay_statics)
        controller = valid(statics) and statics:GetPlayerController(world, 0) or nil
        if not valid(controller) or not controller:IsLocalController() or not same(controller:GetWorld(), world) then
            controller = nil
        end
    end
    -- The title handoff can load a world before its local controller exists.
    -- A world-context widget can cover the viewport during that interval.
    local widget = api:Create(world, class, controller)
    if not valid(widget) or not valid(widget.Image_0) then return end
    cover.widget, cover.widget_world, cover.world = widget, world, address
    widget:SetVisibility(3)
    widget:AddToViewport(15000)
    if not widget:IsInViewport() then
        remove(cover, world)
        return
    end
    if cover.opaque_start or cover.animated or cover.source ~= address then
        -- Keep the stock fade in the playable source. An intermediate title
        -- or other replacement must already be opaque on its first frame.
        widget:StopAllAnimations()
        widget:SetRenderOpacity(1)
        widget.Image_0:SetRenderOpacity(1)
    end
    cover.animated, cover.shown = true, true
end

local function register_load_hook()
    if load_hook_registered or type(RegisterLoadMapPostHook) ~= "function" then return end
    load_hook_registered = pcall(RegisterLoadMapPostHook, function(_, loaded)
        if not current then return end
        pcall(function()
            local world = loaded:get()
            local cover = active_cover(world)
            if cover then mount(cover, world) end
        end)
    end)
end

local function play_cue(cover, world)
    if cover.cue_attempted or cover.source ~= world:GetAddress() then return end
    local statics, sound = StaticFindObject(gameplay_statics), asset(transition_sound)
    if not valid(statics) or not valid(sound) then return end
    cover.cue_attempted = true
    -- Muted replicas may not receive an AudioComponent although the engine
    -- successfully dispatched the same stock cue.
    local dispatched = pcall(function()
        statics:SpawnSound2D(world, sound, 1, 1, 0, nil, true, true)
    end)
    last_cue.dispatched = dispatched
end

function loading.refresh(get_world)
    if not current then return end
    local world = get_world()
    local cover = active_cover(world)
    if cover then mount(cover, world) end
end

function loading.sync(state, phase)
    local cover = active_cover(state.world)
    local checking_cover = cover and cover.seat == "guest" and state.map == cover.destination
    local ready = finish_loading(state, phase, checking_cover)
    if not cover then return end
    if checking_cover and ready then
        loading.clear(cover.destination, state.world)
        return
    end
    if not valid(state.world) then return end
    play_cue(cover, state.world)
    mount(cover, state.world, state.controller)
end

function loading.begin(state, phase, destination)
    local seat = seats[phase]
    if not seat or not world_path.leaf(destination)
        or not valid(state.world) then return false end
    local previous = active_cover(state.world)
    if previous and previous.destination == destination and previous.seat == seat then
        pcall(loading.sync, state, phase)
        return true
    end
    if not valid(state.world.OwningGameInstance) then return false end
    loading.clear(nil, state.world)
    current = {destination = destination, seat = seat, expires = os.time() + 45,
        opaque_start = seat == "guest" and (phase == "ready" or phase == "leaving"),
        source = state.world:GetAddress(), instance = state.world.OwningGameInstance:GetAddress()}
    last_cue = {destination = destination, seat = seat, dispatched = false}
    register_load_hook()
    pcall(loading.sync, state, phase)
    return true
end

function loading.rows(row)
    local rows = {}
    if current and current.shown then
        rows[#rows + 1] = row("native-zone-loading-cover", current.destination)
    end
    if last_cue then
        rows[#rows + 1] = row("native-zone-loading-cue", last_cue.destination, last_cue.seat, last_cue.dispatched and 1 or 0)
    end
    return rows
end

return loading

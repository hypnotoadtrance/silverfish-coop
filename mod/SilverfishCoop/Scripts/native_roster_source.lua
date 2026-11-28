-- Reflection fallback for the unscoped source runner.
local controller_class = "PlayerControler_FP_C"
local pawn_class = "Player_FP_C"
local connection_class_path = "/Script/Engine.NetConnection"
local max_connections = 16

local function valid(object)
    return object ~= nil and object ~= false and object:IsValid()
end

local function same(first, second)
    return valid(first) and valid(second) and first:GetAddress() == second:GetAddress()
end

local function stock_identity(name)
    return type(name) == "string" and #name > 0 and #name <= 512
        and not name:find("[%c]") and not name:find("Default__", 1, true)
end

local function stock_name(object)
    local name = object:GetFullName()
    if stock_identity(name) then return name end
end

local function actor_name(actor, class, world)
    if not valid(actor) or not same(actor:GetWorld(), world) or not actor:HasAuthority()
        or actor:IsActorBeingDestroyed() then
        return
    end
    local name = stock_name(actor)
    if name and name:match("^" .. class .. " ") then return name end
end

local function qualified_host(state)
    local world, controller = state.world, state.controller
    local host = state.local_pawn
    if not valid(world) or world:GetFullName():match("^World (/[^%.:]+)%.") ~= state.map
        or not host or not same(controller, host.controller_object)
        or not actor_name(controller, controller_class, world) or not controller:IsLocalController()
        or not actor_name(host.pawn, pawn_class, world) or not same(controller.Pawn, host.pawn)
        or not same(host.pawn.Controller, controller) then
        return
    end
    return world
end

local function participant(connection, world)
    local controller = connection.PlayerController
    local name = actor_name(controller, controller_class, world)
    if not name or controller:IsLocalController() or not same(controller.Player, connection)
        or not same(connection.OwningActor, controller) then
        return "joining", "-", "-"
    end
    if valid(controller.NetConnection) and not same(controller.NetConnection, connection) then
        return "joining", "-", "-"
    end

    local pawn = controller.Pawn
    local pawn_name = actor_name(pawn, pawn_class, world)
    if not pawn_name or not same(pawn.Controller, controller) then return "joining", name, "-" end
    return "ready", name, pawn_name, pawn
end

local function census(state)
    local world = qualified_host(state)
    if not world then return nil, "host_unavailable" end
    local driver = world.NetDriver
    if not valid(driver) or not same(driver.World, world) or valid(driver.ServerConnection) then
        return nil, "listen_driver_unavailable"
    end
    local driver_name = stock_name(driver)
    if not driver_name then return nil, "listen_driver_identity_unavailable" end
    local connections = driver.ClientConnections
    local count = connections:GetArrayNum()
    if type(count) ~= "number" or not math.tointeger(count) or count < 0 or count > max_connections
        or count ~= state.clients then
        return nil, "connection_count_unqualified"
    end
    local connection_class = count > 0 and StaticFindObject(connection_class_path)
    if count > 0 and not valid(connection_class) then return nil, "connection_class_unavailable" end

    local observed = { world = world:GetAddress(), driver = driver:GetAddress(), driver_name = driver_name, guests = {} }
    local connection_addresses, connection_names, ready_controllers, ready_pawns = {}, {}, {}, {}
    -- UE4SS TArray reads use one-based indices. Stay within the observed length.
    for index = 1, count do
        local connection = connections[index]
        if not valid(connection) or not connection:IsA(connection_class) or not same(connection.Driver, driver) then
            return nil, "connection_membership_unqualified"
        end
        local address, name = connection:GetAddress(), stock_name(connection)
        if not name or connection_addresses[address] or connection_names[name] then
            return nil, "connection_identity_ambiguous"
        end
        connection_addresses[address], connection_names[name] = true, true

        local status, controller, pawn, pawn_object = participant(connection, world)
        if status == "ready" then
            if ready_controllers[controller] or ready_pawns[pawn] then return nil, "participant_identity_ambiguous" end
            ready_controllers[controller], ready_pawns[pawn] = true, true
        end
        observed.guests[#observed.guests + 1] = {
            address = address, name = name, status = status, controller = controller, pawn = pawn,
            pawn_object = pawn_object,
        }
    end
    return observed
end

return census

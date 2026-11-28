local native_roster = {}

local last_scope
local next_driver_id = 0
local next_connection_id = 0

local function census(state)
    local observe = SilverfishObserveNativeHostRoster
    if type(observe) == "function" then
        local host = state.local_pawn
        if not host then return nil, "host_unavailable" end
        return observe(state.world, state.map, state.controller, host.pawn, state.clients)
    end
    if os.getenv("SILVERFISH_COOP_RESIDENT_TITLE") == "1" or os.getenv("SILVERFISH_COOP_EMBEDDED_ENGINE") == "1" then
        return nil, "native_roster_binding_unavailable"
    end
    return require("native_roster_source")(state)
end

function native_roster.rows(state, phase, status_row)
    if phase ~= "hosting" or not state.listening or state.server then
        last_scope = nil
        return {}
    end
    local ok, observed, reason = pcall(census, state)
    if not ok then observed, reason = nil, "reflection_unavailable" end
    if not observed then
        return { status_row("native-roster-state", "unavailable", "-", state.clients or 0, reason) }
    end

    local previous
    if last_scope and last_scope.world == observed.world and last_scope.driver == observed.driver
        and last_scope.driver_name == observed.driver_name then
        observed.id, previous = last_scope.id, last_scope.by_address
    else
        next_driver_id = next_driver_id + 1
        observed.id = "d" .. next_driver_id
        previous = {}
    end
    observed.by_address = {}
    local rows = { status_row("native-roster-state", "qualified", observed.id, #observed.guests, "") }
    for _, guest in ipairs(observed.guests) do
        local prior = previous[guest.address]
        local identity
        if prior and prior.name == guest.name then
            identity = prior.id
        else
            next_connection_id = next_connection_id + 1
            identity = "c" .. next_connection_id
        end
        observed.by_address[guest.address] = { id = identity, name = guest.name }
        rows[#rows + 1] = status_row("native-roster", guest.status, identity, guest.name, guest.controller, guest.pawn)
    end
    last_scope = observed
    return rows, observed
end

local function finite(value)
    return type(value) == "number" and value == value and math.abs(value) < math.huge
end

function native_roster.verify_party_departure(state, phase, fields, stock_crossing)
    if #fields < 8 or #fields > 24 or (#fields - 8) % 4 ~= 0 then return "native_roster_unavailable" end
    if phase ~= "hosting" or state.map ~= fields[4] or not last_scope or last_scope.id ~= fields[6] then
        return "travel_source_changed"
    end
    local host = state.local_pawn
    if not host or host.name ~= fields[7] or host.controller ~= fields[8] then return "travel_source_changed" end
    local observed = census(state)
    if not observed then return "native_roster_unavailable" end
    if observed.world ~= last_scope.world or observed.driver ~= last_scope.driver
        or observed.driver_name ~= last_scope.driver_name then
        return "travel_source_changed"
    end
    if #observed.guests ~= (#fields - 8) / 4 then return "native_roster_unavailable" end
    local indexed = {}
    for _, guest in ipairs(observed.guests) do
        local prior = last_scope.by_address[guest.address]
        if not prior or prior.name ~= guest.name or guest.status ~= "ready" then return "native_roster_unavailable" end
        indexed[prior.id] = guest
    end

    local location = host.pawn:K2_GetActorLocation()
    if not (finite(location.X) and finite(location.Y) and finite(location.Z)) then
        return "game_snapshot_unavailable"
    end
    for index = 9, #fields, 4 do
        local id = fields[index]
        local guest = indexed[id]
        if not guest or guest.name ~= fields[index + 1] or guest.controller ~= fields[index + 2]
            or guest.pawn ~= fields[index + 3] then
            return "native_roster_unavailable"
        end
        indexed[id] = nil
        local other = guest.pawn_object:K2_GetActorLocation()
        local dx, dy, dz = other.X - location.X, other.Y - location.Y, other.Z - location.Z
        local squared_distance = dx * dx + dy * dy + dz * dz
        if not finite(squared_distance) then return "game_snapshot_unavailable" end
        if not stock_crossing and squared_distance > 1500 * 1500 then return "travel_blocked:" .. ((index - 9) // 4 + 1) end
    end
end

return native_roster

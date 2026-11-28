local board_source = {}
local world_path = require("world_path")

local statics_path = "/Script/Engine.Default__GameplayStatics"
local receiver_path = "/Game/Classes/ScriptingActors/GlobalPing_ScriptingReciver_BP.GlobalPing_ScriptingReciver_BP_C"
local dialogue_path = "/Game/Classes/ScriptingActors/Dialogue_Controler_BP.Dialogue_Controler_BP_C"
local npc_path = "/Game/Classes/NPCs/NPC_Assets/NPC_Master_BP.NPC_Master_BP_C"
local row_schema = "/Game/Classes/Libraries/Structs/Conversation_Struct.Conversation_Struct"
local line_field = "NPC_Dialogue_3_CE4B2EF741973F79EF3C89BB03B96687"
local response_field = "PlayerResponces_6_DA452ED342AF8EEEC7BD299C134AF0F3"
local speaker_field = "Target_Speaker_28_B9614ED64813B7DA696AB3AD3BE16DC4"
local ignore_speaker = "Ignore_TargetClass_11_6074F1FD435E9273F25B45B157A03ECE"
local fallback_field = "FallbackPointer_24_9DB7DB6F4078EDB4D209A5B9751FB7A1"
local next_field = "NextConvo_8_59FA977C44DA6739371CD9992F385F4F"
local ping_field = "GlobalPings_38_DB12D37348CDE946D7BA20BD3DE97CDD"

local function valid(value) return value and value:IsValid() end
local function same(left, right)
    return valid(left) and valid(right) and left:GetAddress() == right:GetAddress()
end

local function text(value)
    if type(value) == "userdata" then value = value:ToString() end
    if type(value) == "string" and #value > 0 and #value <= 256 then return value end
end

local function actors(statics, world, class)
    local found = {}
    if valid(class) then statics:GetAllActorsOfClass(world, class, found) end
    return found.OutActors or found
end

local function unwrap(actor)
    if actor and type(actor.type) == "function" and actor:type() == "RemoteUnrealParam" then return actor:get() end
    return actor
end

local function placed(actor, class, world)
    return valid(actor) and same(actor:GetClass(), class) and actor:HasAuthority()
        and actor:HasAnyFlags(EObjectFlags.RF_WasLoaded) and world_path.visible_actor_level(actor, world)
end

local function linked_pings(statics, world, board)
    local class = StaticFindObject(receiver_path)
    local pings = {}
    for _, entry in ipairs(actors(statics, world, class)) do
        local receiver = unwrap(entry)
        if placed(receiver, class, world) then
            local ping, targets = text(receiver.Ping_ID), receiver.ActorsToPower
            local count = targets and targets:GetArrayNum()
            if ping and count and count <= 32 then
                for index = 1, count do
                    if same(unwrap(targets[index]), board) then pings[ping] = true; break end
                end
            end
        end
    end
    return pings
end

local function conversation_in_reach(dialogue, schema, pings, near_speaker)
    local queue, seen = {}, {}
    local function add(pointer, speaker)
        local data = pointer and pointer.DataTable
        local name = pointer and text(pointer.RowName)
        if not valid(data) or not name or name == "None" or #queue >= 64 then return end
        if not same(data:GetRowStruct(), schema) then return end
        local key = data:GetFullName() .. ":" .. name .. ":" .. (valid(speaker) and speaker:GetFullName() or "-")
        if seen[key] then return end
        seen[key] = true
        queue[#queue + 1] = {table = data, name = name, speaker = speaker}
    end
    add(dialogue.ConversationPointer)
    add(dialogue.FirstMeet_Pointer)
    for _, entry in ipairs(queue) do
        local row = entry.table:FindRow(entry.name)
        local lines, choices = row and row[line_field], row and row[response_field]
        local line_count = lines and lines:GetArrayNum()
        local choice_count = choices and choices:GetArrayNum()
        if line_count and line_count <= 32 and choice_count and choice_count <= 32 then
            local speaker = entry.speaker
            for index = 1, line_count do
                local line = lines[index]
                if line then
                    if line[ignore_speaker] ~= true then speaker = line[speaker_field] end
                    add(line[fallback_field], speaker)
                end
            end
            for index = 1, choice_count do
                local choice = choices[index]
                if choice then
                    local signals = choice[ping_field]
                    local count = signals and signals:GetArrayNum()
                    if count and count <= 32 then
                        for signal = 1, count do
                            if pings[text(signals[signal])] and near_speaker(speaker) then return true end
                        end
                    end
                    add(choice[next_field], speaker)
                end
            end
        end
    end
    return false
end

function board_source.in_reach(world, board, point, range)
    local statics, schema, npc_base = StaticFindObject(statics_path), StaticFindObject(row_schema), StaticFindObject(npc_path)
    if not valid(statics) or not valid(schema) or not valid(npc_base) then return false end
    local pings = linked_pings(statics, world, board)
    if next(pings) == nil then return false end
    local speakers = {}
    local function near_speaker(class)
        if not valid(class) or not class:IsChildOf(npc_base) then return false end
        local key = class:GetAddress()
        if speakers[key] ~= nil then return speakers[key] end
        for _, entry in ipairs(actors(statics, world, class)) do
            local npc = unwrap(entry)
            if valid(npc) and npc:IsA(class) and npc:HasAuthority() and npc.Alive == true
                and world_path.visible_actor_level(npc, world) then
                local location = npc:K2_GetActorLocation()
                local distance = (point.X - location.X)^2 + (point.Y - location.Y)^2 + (point.Z - location.Z)^2
                if distance <= range ^ 2 then speakers[key] = true; return true end
            end
        end
        speakers[key] = false
        return false
    end
    local class = StaticFindObject(dialogue_path)
    for _, entry in ipairs(actors(statics, world, class)) do
        local dialogue = unwrap(entry)
        if placed(dialogue, class, world) and conversation_in_reach(dialogue, schema, pings, near_speaker) then return true end
    end
    return false
end

return board_source

package.path = "mod/SilverfishCoop/Scripts/?.lua;" .. package.path

local function object(name)
    local value = {}
    function value:IsValid() return true end
    function value:GetAddress() return self end
    function value:GetFullName() return name end
    return value
end

local function array(...)
    local values = {...}
    function values:GetArrayNum() return #self end
    return values
end

local world = object("World Current")
world.PersistentLevel = object("Level Current")
local function actor(name, class)
    local value = object(name)
    value.world, value.placed = world, true
    function value:GetWorld() return self.world end
    function value:GetOuter() return world.PersistentLevel end
    function value:IsActorBeingDestroyed() return false end
    function value:HasAnyFlags() return self.placed end
    function value:HasAuthority() return true end
    function value:GetClass() return class end
    function value:IsA(other) return other == class end
    return value
end

local statics = object("GameplayStatics")
local receiver_class = object("GlobalPing receiver")
local dialogue_class = object("Dialogue controller")
local schema = object("Conversation_Struct")
local npc_class, npc_base = object("Broker"), object("NPC master")
function npc_class:IsChildOf(other) return other == npc_base end

local board, other_board = actor("Black Market board"), actor("Other board")
local npc = actor("Broker", npc_class)
npc.Alive = true
function npc:K2_GetActorLocation() return {X = 0, Y = 0, Z = 0} end
local receiver = actor("Authored board receiver", receiver_class)
receiver.Ping_ID, receiver.ActorsToPower = "Open_BountyBoard", array(board)
local dialogue = actor("Authored controller", dialogue_class)
local table_asset = object("Broker conversation DataTable")
function table_asset:GetRowStruct() return schema end

local lines = "NPC_Dialogue_3_CE4B2EF741973F79EF3C89BB03B96687"
local responses = "PlayerResponces_6_DA452ED342AF8EEEC7BD299C134AF0F3"
local speaker = "Target_Speaker_28_B9614ED64813B7DA696AB3AD3BE16DC4"
local same_speaker = "Ignore_TargetClass_11_6074F1FD435E9273F25B45B157A03ECE"
local next_conversation = "NextConvo_8_59FA977C44DA6739371CD9992F385F4F"
local pings = "GlobalPings_38_DB12D37348CDE946D7BA20BD3DE97CDD"
local root = {DataTable = table_asset, RowName = "Broker_Default"}
local next_row = {DataTable = table_asset, RowName = "Next"}
local answer = {[pings] = array("Open_BountyBoard")}
local dialogue_rows = {
    Broker_Default = {[lines] = array({[speaker] = npc_class}), [responses] = array(answer)},
    Next = {[lines] = array({[same_speaker] = true}), [responses] = array(answer, {[next_conversation] = root})},
}
function table_asset:FindRow(name) return dialogue_rows[name] end
dialogue.ConversationPointer = root

local classes = {[dialogue_class] = {dialogue}, [receiver_class] = {receiver}, [npc_class] = {npc}}
function statics:GetAllActorsOfClass(current, class, output)
    assert(current == world)
    output.OutActors = classes[class]
end
EObjectFlags = {RF_WasLoaded = 1}
local assets = {
    ["/Script/Engine.Default__GameplayStatics"] = statics,
    ["/Game/Classes/ScriptingActors/GlobalPing_ScriptingReciver_BP.GlobalPing_ScriptingReciver_BP_C"] = receiver_class,
    ["/Game/Classes/ScriptingActors/Dialogue_Controler_BP.Dialogue_Controler_BP_C"] = dialogue_class,
    ["/Game/Classes/NPCs/NPC_Assets/NPC_Master_BP.NPC_Master_BP_C"] = npc_base,
    ["/Game/Classes/Libraries/Structs/Conversation_Struct.Conversation_Struct"] = schema,
}
function StaticFindObject(path) return assets[path] end

local source = require("native_dialogue_board_source")
local point = {X = 350, Y = 0, Z = 0}
assert(source.in_reach(world, board, point, 400))
assert(not source.in_reach(world, other_board, point, 400))
assert(not source.in_reach(world, board, {X = 401, Y = 0, Z = 0}, 400))
npc.Alive = false
assert(not source.in_reach(world, board, point, 400))
npc.Alive = true
npc.world = object("World Retired")
assert(not source.in_reach(world, board, point, 400))
npc.world = world
receiver.placed = false
assert(not source.in_reach(world, board, point, 400))
receiver.placed = true
dialogue_rows.Broker_Default[responses] = array({[pings] = array("Unrelated")})
assert(not source.in_reach(world, board, point, 400))
dialogue_rows.Broker_Default[responses] = array({[next_conversation] = next_row})
assert(source.in_reach(world, board, point, 400))
answer[pings] = array("Unrelated")
assert(not source.in_reach(world, board, point, 400))

print("Authored dialogue board access verifies the linked board and its live speaker")

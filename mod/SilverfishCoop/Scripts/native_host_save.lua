local host_save = {}
local save_scope = require("native_save_scope")

local main_menu = "/Game/Classes/Maps/MainMenu_P"
local statics_path = "/Script/Engine.Default__GameplayStatics"
local instance_path = "/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C"
local save_path = "/Game/Classes/Global/SaveGame_BP.SaveGame_BP_C"
local controller_path = "/Game/Classes/Player/PlayerControler_FP.PlayerControler_FP_C"
local pawn_path = "/Game/Classes/Player/Player_FP.Player_FP_C"
local extraction_fields = {
    "ExtractionMode_45_FC0B60E8470417127E7367B262395F41",
    "Items_KeptOnDeath_14_9602AB054254974168B43BB0C2924307",
    "Drop_BonePile_43_877E5A2C4F77E5E91CB0ED82EBC3738D",
    "LoseSlot_PerDeath_41_60DB8A134132D666D7FD9E9714F51A77",
}
local receipt

local function valid(object)
    return object ~= nil and object ~= false and object:IsValid()
end

local function same(first, second)
    return valid(first) and valid(second) and first:GetAddress() == second:GetAddress()
end

local function exact(object, path)
    if not valid(object) or object:GetFullName():find("Default__", 1, true) then return false end
    return same(object:GetClass(), StaticFindObject(path))
end

local function generation_slot(slot)
    return type(slot) == "string" and #slot == 39 and slot:match("^SFCoop_[0-9a-f]+$") ~= nil
end

local function owner(state)
    local controller, world = state.controller, state.world
    if not valid(world) or not exact(controller, controller_path) or not controller:IsLocalController()
        or not controller:HasAuthority() or not same(controller:GetWorld(), world) or state.server
        or world:GetFullName():match("^World (/[^%.:]+)%.") ~= state.map then
        return
    end
    local statics = StaticFindObject(statics_path)
    local instance = valid(statics) and statics:GetGameInstance(controller)
    if not exact(instance, instance_path) or not exact(instance.SaveSlot_Ref, save_path) then return end
    return instance, statics
end

function host_save.canonical_host(state, phase)
    if phase ~= "hosting" or not state.listening or not state.local_pawn then return end
    local instance, statics = owner(state)
    if not instance then return end
    local pawn = state.local_pawn.pawn
    if not exact(pawn, pawn_path) or not pawn:HasAuthority() or not same(state.controller.Pawn, pawn)
        or not same(pawn.Controller, state.controller) or not same(pawn:GetWorld(), state.world)
        or not same(pawn.Save, instance.SaveSlot_Ref) then
        return
    end
    return instance, pawn, statics
end

local function summary(save)
    local seed = math.tointeger(save.InstanceSeed)
    local backpack = save.PlayerBackpack
    local equipment = save.PlayerEquipment
    local backpack_count = backpack and math.tointeger(backpack:GetArrayNum())
    local equipment_count = equipment and math.tointeger(equipment:GetArrayNum())
    if not seed or seed < -2147483648 or seed > 2147483647
        or not backpack_count or backpack_count < 0 or not equipment_count or equipment_count < 0 then
        error("The canonical stock save summary is unavailable", 0)
    end
    return { seed = seed, backpack = backpack_count, equipment = equipment_count }
end

local function eather_remainder(instance)
    local carry = instance.EatherRemainder
    if type(carry) == "number" and carry == carry and carry >= 0 and carry < 1 then return carry end
end

local function matches_extraction(save, rules)
    local observed = save.GameRules
    for index, field in ipairs(extraction_fields) do
        if observed[field] ~= rules[index] then return false end
    end
    return true
end

function host_save.prepare_extraction(state, phase, keep_text, drops_text, shrink_text)
    local keep = math.tointeger(tonumber(keep_text))
    if phase ~= "ready" or state.map ~= main_menu or state.listening or not keep or keep < 0 or keep > 10
        or (drops_text ~= "0" and drops_text ~= "1") or (shrink_text ~= "0" and shrink_text ~= "1") then
        error("Stock extraction settings require the staged title menu and exact rule values", 0)
    end
    local instance = owner(state)
    if not instance then error("The staged title menu does not have a canonical stock save", 0) end
    local save = instance.SaveSlot_Ref
    local values = {true, keep, drops_text == "1", shrink_text == "1"}
    local rules, previous = save.GameRules, {}
    for index, field in ipairs(extraction_fields) do
        local value = rules[field]
        if type(value) ~= type(values[index]) then error("The stock extraction rules are unavailable", 0) end
        previous[index] = value
    end
    local ok, confirmed = pcall(function()
        for index, field in ipairs(extraction_fields) do rules[field] = values[index] end
        return matches_extraction(save, values)
    end)
    if not ok or not confirmed then
        for index, field in ipairs(extraction_fields) do rules[field] = previous[index] end
        if not matches_extraction(save, previous) then error("Stock extraction rollback did not verify", 0) end
        error("The stock extraction settings did not verify", 0)
    end
    return "canonical stock extraction settings prepared before travel"
end

local function unscoped_source_allowed()
    return not save_scope.selected() and os.getenv("SILVERFISH_COOP_RESIDENT_TITLE") ~= "1"
        and os.getenv("SILVERFISH_COOP_EMBEDDED_ENGINE") ~= "1"
        and (os.getenv("SILVERFISH_COOP_NATIVE_ZONE") == "1" or os.getenv("SILVERFISH_COOP_NATIVE_GUEST_SAVE") == "1")
end

function host_save.capture(state, phase, slot, typed_inventory)
    if not generation_slot(slot) then error("An exact co-op save generation slot is required", 0) end
    local instance, pawn, statics = host_save.canonical_host(state, phase)
    if not instance then error("The authoritative host does not have a canonical stock save", 0) end
    local save, map, name = instance.SaveSlot_Ref, state.map, pawn:GetFullName()
    local readback, carry
    if unscoped_source_allowed() then
        -- The source runner launches with a dedicated Unreal user directory.
        local source = require("native_host_save_source")
        readback = source.capture(instance, pawn, statics, slot, typed_inventory, summary, extraction_fields)
        carry = eather_remainder(instance)
    else
        local capture = SilverfishCaptureNativeHostGeneration
        if type(capture) ~= "function" then error("The native host save capture is unavailable", 0) end
        local result, reason = capture(state.world, state.controller, pawn, slot, map, typed_inventory == true)
        if not result then error(reason or "The native host save capture did not verify", 0) end
        if result.slot ~= slot or result.map ~= map or result.pawn ~= name then
            error("The native host save capture did not match the current host", 0)
        end
        readback = { seed = result.seed, backpack = result.backpack_count, equipment = result.equipment_count }
        carry = result.eather_remainder
    end
    receipt = { kind = "captured", slot = slot, map = map, pawn = name, instance = instance:GetAddress(),
        save = save:GetAddress(), summary = readback, carry = carry }
    return "canonical stock host save captured"
end

local function prepare_source(instance, statics, slot, carry)
    local previous = instance.SaveSlot_Ref
    local old_autosave = instance.SaveAfterTransition
    if type(old_autosave) ~= "boolean" then error("The stock transition autosave flag is unavailable", 0) end
    local old_carry = eather_remainder(instance)
    if carry ~= nil and old_carry == nil then
        error("The stock Eather carry from the co-op save is invalid", 0)
    end
    local loaded = statics:LoadGameFromSlot(slot, 0)
    if not exact(loaded, save_path) or same(loaded, previous) then error("Stock co-op save generation could not be loaded", 0) end
    local observed = summary(loaded)
    instance.SaveSlot_Ref = loaded
    if not same(instance.SaveSlot_Ref, loaded) then
        instance.SaveSlot_Ref = previous
        error("Stock GameInstance did not retain the loaded co-op save", 0)
    end
    if carry ~= nil then
        instance.EatherRemainder = carry
        if eather_remainder(instance) ~= carry then
            instance.EatherRemainder = old_carry
            instance.SaveSlot_Ref = previous
            error("The stock Eather carry did not survive restore", 0)
        end
    end
    instance.SaveAfterTransition = false
    if instance.SaveAfterTransition ~= false then
        instance.SaveAfterTransition = old_autosave
        if carry ~= nil then instance.EatherRemainder = old_carry end
        instance.SaveSlot_Ref = previous
        error("The isolated co-op restore could not disable stock transition autosave", 0)
    end
    return observed, loaded:GetAddress()
end

function host_save.prepare(state, phase, slot, carry_text)
    if not generation_slot(slot) then error("An exact co-op save generation slot is required", 0) end
    if phase ~= "ready" or state.map ~= main_menu or state.listening then
        error("Load the co-op save generation before leaving the staged title menu", 0)
    end
    local instance, statics = owner(state)
    if not instance then error("The staged title menu does not have a canonical stock save", 0) end
    local carry = tonumber(carry_text)
    if carry_text and (not carry or carry ~= carry or carry < 0 or carry >= 1) then
        error("The stock Eather carry from the co-op save is invalid", 0)
    end
    local readback, address
    if unscoped_source_allowed() then
        readback, address = prepare_source(instance, statics, slot, carry)
    else
        local prepare = SilverfishPrepareNativeHostGeneration
        if type(prepare) ~= "function" then error("The native host save preparation is unavailable", 0) end
        local result, reason = prepare(state.world, state.controller, slot, carry)
        if not result then error(reason or "The native host save preparation did not verify", 0) end
        local installed = instance.SaveSlot_Ref
        if result.slot ~= slot or result.instance ~= instance:GetAddress() or not valid(installed)
            or result.save ~= installed:GetAddress() or result.eather_remainder ~= carry then
            error("The native host save preparation did not match the current host", 0)
        end
        readback = { seed = result.seed, backpack = result.backpack_count, equipment = result.equipment_count }
        address = result.save
    end
    receipt = { kind = "prepared", slot = slot, instance = instance:GetAddress(), save = address,
        summary = readback, carry = carry }
    return "canonical stock host save prepared before travel"
end

local function prepared_owner_matches(instance)
    return receipt.instance == instance:GetAddress() and receipt.save == instance.SaveSlot_Ref:GetAddress()
        and (receipt.carry == nil or eather_remainder(instance) == receipt.carry)
end

function host_save.restored_save(state, phase, expected_pawn)
    if not receipt or receipt.kind ~= "prepared" then return end
    local instance, pawn = host_save.canonical_host(state, phase)
    if instance and same(pawn, expected_pawn) and prepared_owner_matches(instance) then
        return instance.SaveSlot_Ref
    end
end

local function status_host(state, phase, observed)
    if observed and observed.state == state and observed.world == state.world and observed.map == state.map
        and observed.controller == state.controller and phase == "hosting" and state.listening and not state.server then
        local world, controller = state.world, state.controller
        local instance, pawn, save = observed.instance, observed.pawn, observed.save
        -- Reuse the exact class and map checks from this status build. Stock callbacks
        -- can change live bindings while other rows are being collected.
        if valid(world) and valid(controller) and valid(pawn) and valid(instance)
            and controller:IsLocalController() and controller:HasAuthority() and pawn:HasAuthority()
            and same(controller:GetWorld(), world) and same(pawn:GetWorld(), world)
            and same(state.local_pawn and state.local_pawn.pawn, pawn)
            and same(controller.Pawn, pawn) and same(pawn.Controller, controller)
            and same(world.OwningGameInstance, instance)
            and same(instance.SaveSlot_Ref, save) and same(pawn.Save, save) then
            return instance, pawn
        end
    end
    return host_save.canonical_host(state, phase)
end

function host_save.rows(state, phase, status_row, observed_host)
    if not receipt then return {} end
    local kind, pawn_name = receipt.kind, receipt.pawn or ""
    if kind == "prepared" then
        if phase == "ready" and state.map == main_menu then
            local instance = owner(state)
            if not instance or receipt.instance ~= instance:GetAddress() or receipt.save ~= instance.SaveSlot_Ref:GetAddress() then
                kind = "changed"
            end
        elseif phase == "hosting" then
            local instance, pawn = status_host(state, phase, observed_host)
            instance = instance or owner(state)
            receipt.arrival_seen = receipt.arrival_seen or os.time()
            if instance and not prepared_owner_matches(instance) then
                kind = "changed"
            elseif pawn then
                kind, pawn_name = "restored", pawn:GetFullName()
            else
                kind = os.time() - receipt.arrival_seen < 3 and "verifying" or "changed"
            end
        else
            return {}
        end
    elseif phase ~= "hosting" or state.map ~= receipt.map then
        return {}
    else
        local instance, pawn = status_host(state, phase, observed_host)
        if not instance or receipt.instance ~= instance:GetAddress() or receipt.save ~= instance.SaveSlot_Ref:GetAddress()
            or receipt.pawn ~= pawn:GetFullName() then
            kind = "changed"
        end
    end
    local observed = receipt.summary
    return { status_row("native-host-save", kind, receipt.slot, state.map, pawn_name,
        observed.seed, observed.backpack, observed.equipment,
        receipt.carry and string.format("%.17g", receipt.carry) or "-") }
end

return host_save

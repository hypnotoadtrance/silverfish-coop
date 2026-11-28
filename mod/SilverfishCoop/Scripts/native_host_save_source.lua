local source = {}

local function same(first, second)
    return first and second and first:IsValid() and second:IsValid() and first:GetAddress() == second:GetAddress()
end

-- Only the development runner's unscoped, dedicated Unreal user directory uses this path.
function source.capture(instance, pawn, statics, slot, typed_inventory, summary, extraction_fields)
    local save = instance.SaveSlot_Ref
    local save_class = save:GetClass()
    local observed = summary(save)
    local rules, extraction = save.GameRules, {}
    for index, field in ipairs(extraction_fields) do extraction[index] = rules[field] end
    if statics:DoesSaveGameExist(slot, 0) ~= false then error("The co-op save generation already exists", 0) end
    if statics:SaveGameToSlot(save, slot, 0) ~= true then error("Stock save serialization failed", 0) end

    local verified = statics:LoadGameFromSlot(slot, 0)
    if not verified or not verified:IsValid() or verified:GetFullName():find("Default__", 1, true)
        or not same(verified:GetClass(), save_class) or same(verified, save)
        or not same(instance.SaveSlot_Ref, save) or not same(pawn.Save, save) then
        error("The co-op save generation failed stock readback", 0)
    end
    local readback = summary(verified)
    if observed.seed ~= readback.seed or observed.backpack ~= readback.backpack or observed.equipment ~= readback.equipment then
        error("The co-op save generation summary did not survive stock serialization", 0)
    end
    local read_rules = verified.GameRules
    for index, field in ipairs(extraction_fields) do
        if read_rules[field] ~= extraction[index] then
            error("The co-op save generation summary did not survive stock serialization", 0)
        end
    end

    local verify = SilverfishVerifyNativeStashSave
    if typed_inventory and type(verify) ~= "function"
        or type(verify) == "function" and (typed_inventory or save.Stashes:GetArrayNum() > 0 or verified.Stashes:GetArrayNum() > 0)
        and verify(save:GetAddress(), verified:GetAddress()) ~= true then
        error("The canonical stash and backpack did not survive stock serialization", 0)
    end
    return readback
end

return source

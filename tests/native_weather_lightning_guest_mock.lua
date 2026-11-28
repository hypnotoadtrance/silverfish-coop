package.path = "mod/SilverfishCoop/Scripts/?.lua;" .. package.path

local function object(full_name)
    local value = {live = true}
    function value:IsValid() return self.live end
    function value:GetAddress() return self end
    function value:GetFullName() return full_name end
    return value
end

local now, lights = 0, {}
local statics = object("GameplayStatics")
function statics:GetRealTimeSeconds() return now end
function statics:SpawnSoundAtLocation() end
local niagara = object("NiagaraFunctionLibrary")
function niagara:SpawnSystemAtLocation() end
local assets = {
    ["/Script/Engine.Default__GameplayStatics"] = statics,
    ["/Script/Niagara.Default__NiagaraFunctionLibrary"] = niagara,
    ["/Script/Engine.DirectionalLightComponent"] = object("DirectionalLightComponent"),
}
function StaticFindObject(path)
    if assets[path] then return assets[path] end
    local kind = path:match("/PFX/") and "NiagaraSystem" or "MetaSoundSource"
    return object(kind .. " " .. path)
end

local function seat(world)
    local pawn = object("Local pawn")
    function pawn:GetWorld() return world end
    function pawn:IsActorBeingDestroyed() return false end
    function pawn:FinishAddComponent() end
    function pawn:AddComponentByClass()
        local light = object("Temporary flash component")
        function light:GetOwner() return pawn end
        function light:IsVisible() return self.visible end
        function light:SetVisibility(value)
            if self.blocked then error("reflection temporarily unavailable") end
            self.visible = value
        end
        function light:SetIntensity(value)
            if self.blocked then error("reflection temporarily unavailable") end
            self.Intensity = value
        end
        function light:K2_DestroyComponent(owner)
            assert(owner == pawn)
            if self.blocked or self.reject_destroy then error("stock destruction refused") end
            self.live = false
        end
        function light:SetMobility() end
        function light:SetAbsolute() end
        function light:SetAtmosphereSunLight() end
        function light:SetUseTemperature() end
        function light:SetTemperature() end
        function light:SetCastShadows() end
        function light:K2_SetWorldLocationAndRotation() end
        lights[#lights + 1] = light
        return light
    end
    return {world = world, pawn = pawn, statics = statics}
end

local lightning = require("native_weather_lightning_guest")
local first, second = seat(object("First world")), seat(object("Next world"))
local viewport, reads = first.world, 0
local function current_world()
    reads = reads + 1
    return viewport
end
local function strike(current, epoch, serial)
    assert(lightning.play(current, epoch, serial, {X=0, Y=0, Z=0}, {Pitch=0, Yaw=0, Roll=0}) == "played")
    local light = lights[#lights]
    assert(light:IsVisible() and light.Intensity == 6)
    return light
end

lightning.animate(current_world)
assert(reads == 0, "idle lightning should not resolve the viewport")
local initial = strike(first, "visit-a", 1)
now, viewport = .13, nil
lightning.animate(current_world)
assert(reads == 1 and initial.live, "an unavailable viewport cannot authorize object cleanup")
viewport = first.world
initial.reject_destroy = true
lightning.animate(current_world)
assert(initial.live and not initial:IsVisible() and initial.Intensity == 0, "failed destruction must still turn off the flash")

now = .2
local older = strike(first, "visit-a", 2)
now = .26
local newer = strike(first, "visit-a", 3)
now = .34
lightning.animate(current_world)
assert(not older.live and newer:IsVisible(), "overlapping flashes must keep separate deadlines")
now = .39
newer.blocked = true
lightning.animate(current_world)
assert(newer:IsVisible(), "a refused cleanup must keep the active entry")
newer.blocked = false
lightning.animate(current_world)
assert(not newer.live, "the next qualified tick must retry a refused cleanup")

local prior_visit = strike(first, "visit-a", 4)
local current_visit = strike(first, "visit-b", 1)
assert(not prior_visit.live and current_visit:IsVisible(), "changing visits in the same world must retire the prior flash")
function current_visit:GetOwner() error("the retired world's component must not be inspected") end
viewport = second.world
lightning.animate(current_world)
strike(second, "visit-c", 1)
print("verified guest lightning cleanup and independent flash deadlines")

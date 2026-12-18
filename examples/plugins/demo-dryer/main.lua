-- A simulated dryer: one zone, a chamber that warms one degree a second toward the target
-- and counts one simulated minute off the cycle per second. A real plugin sends its
-- hardware's commands from start/stop/set_keep_dry (helix.gcode, helix.http) and reports
-- what the hardware says through d:update.

if not helix.dryer then
    helix.log.warn("this build has no helix.dryer")
    return
end

local ROOM_C = 24
local ZONE = "main"

-- The simulated hardware.
local chamber = { temp = ROOM_C, target = 0, remaining = 0, duration = 0, keep_dry = false }
local d
local ticker

local function phase()
    if chamber.remaining <= 0 then return "idle" end
    if chamber.temp < chamber.target then return "heating" end
    return "holding"
end

local function report()
    local active = chamber.remaining > 0
    d:update({
        zones = {
            [ZONE] = {
                temperature = chamber.temp,
                humidity = active and 20 or 45,
                target = active and chamber.target or false,
                remaining = active and chamber.remaining or false,
                duration = active and chamber.duration or false,
                state = phase(),
                keep_dry = chamber.keep_dry,
            },
        },
    })
end

local function tick()
    if chamber.remaining > 0 then
        if chamber.temp < chamber.target then
            chamber.temp = math.min(chamber.temp + 1, chamber.target)
        end
        chamber.remaining = chamber.remaining - 1
    elseif chamber.temp > ROOM_C then
        chamber.temp = chamber.temp - 1
    end
    report()
end

d = helix.dryer.register({
    id = "demo",
    name = "Demo Dryer",
    limits = { min_temp = 40, max_temp = 70, min_minutes = 30, max_minutes = 720 },
    zones = { { id = ZONE, label = "Chamber" } },
    presets = { { name = "PLA", temp = 55, minutes = 240 }, { name = "PETG", temp = 65, minutes = 360 } },
    keep_dry = { off_stops_cycle = false },
    start = function(zone, temp_c, minutes)
        chamber.target = temp_c
        chamber.remaining = minutes
        chamber.duration = minutes
        report()
    end,
    stop = function(zone)
        chamber.remaining = 0
        chamber.target = 0
        report()
    end,
    set_keep_dry = function(zone, on)
        chamber.keep_dry = on
        report()
    end,
})

ticker = helix.timer.every(1000, tick)
report()

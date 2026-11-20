-- Co-op frame cost by peer position, for tools\optick\gamma_coop_profile.ps1: P0 with no peer
-- (solo, before READY, so test.ps1 has not launched the peer yet), then P1 4 m, P2 ~150 m and
-- P3 ~600 m (the peer at smart terrains), P4 a round-trip level transition. 40 extra creatures
-- fight near the host for the whole run, so the host's own AI load stays put and only the peer's
-- situation changes. At each measure point the host writes a request file the script answers
-- with a 10 s Optick capture, while both roles time their own frames. The Lua VM restarts with
-- each load, so the host keeps its phase in a state file.
local RUN      = command_line():match("%-xrr_run%s+(%S+)") or "1"
local STRESS   = 40
local SETTLE   = 20
local WINDOW   = 10
local AWAY     = "jup_b1"
local PHASE    = "xrr_t_prof_phase"   -- host -> peer: "<seq>|go|x,y,z,fx,fz" / "<seq>|measure|<name>" / "<seq>|done"
local ACK      = "xrr_t_prof_ack"     -- peer -> host: the seq it finished
local RES      = "xrr_t_prof_res"     -- peer -> host: "<name>|frames|mean|worst|creatures|heap_kb"

local function logs_path(name) return getFS():update_path("$logs$", "") .. name end
local STATE = logs_path("xrr_prof_state_" .. RUN .. ".txt")

-- The game's Lua has no os.remove: an empty state file is a cleared one.
local function read_state()
    local file, state = io.open(STATE, "r"), {}
    if not file then return state end
    for line in file:lines() do
        local key, value = line:match("^([^=]+)=(.*)$")
        if key then state[key] = value end
    end
    file:close()
    return state
end

local function write_state(state)
    local file = io.open(STATE, "w")
    for k, v in pairs(state) do file:write(k, "=", v, "\n") end
    file:close()
end

local function exists(path)
    local file = io.open(path, "r")
    if file then file:close() end
    return file ~= nil
end

-- Frame count, mean and worst frame (ms) over sec: the predicate runs once per actor update.
local function frame_stats(t, sec)
    local last = time_global()
    local stop, count, worst = last + sec * 1000, 0, 0
    t.wait_until(function()
        local now = time_global()
        count, worst = count + 1, math.max(worst, now - last)
        last = now
        return now >= stop
    end, sec + 60, "the frame window")
    return count, sec * 1000 / math.max(count, 1), worst
end

local function creatures_online()
    local count = 0
    level.iterate_nearest(db.actor:position(), 1000, function(object)
        if (IsStalker(object) or IsMonster(object)) and object:alive() and object:id() ~= 0 then count = count + 1 end
    end)
    return count
end

local function grid_walk(vid, dir, dist)
    local vertex = level.vertex_in_direction(vid, dir, dist)
    return level.vertex_position(vertex), vertex
end

local function rotated(dir, deg)
    local radians = math.rad(deg)
    local cosine, sine = math.cos(radians), math.sin(radians)
    return vector():set(dir.x * cosine - dir.z * sine, 0, dir.x * sine + dir.z * cosine)
end

local function flat(direction) return vector():set(direction.x, 0, direction.z):normalize() end

local function on_this_level(sm)
    local gg = game_graph()
    return gg:vertex(sm.m_game_vertex_id):level_id() == gg:vertex(db.actor:game_vertex_id()):level_id()
end

-- Close by: a grid step beside the host. Farther: the smart terrain on this level nearest to
-- dist, preferring one at or beyond it; a grid walk stops at the first obstacle.
local function spot_at(dist)
    local actor = db.actor
    if dist < 20 then
        local pos = grid_walk(actor:level_vertex_id(), rotated(flat(actor:direction()), 90), dist)
        return pos, pos:distance_to(actor:position()), "grid"
    end
    local best, best_err, name
    for smart_name, sm in pairs(SIMBOARD.smarts_by_names) do
        if on_this_level(sm) then
            local pos = level.vertex_position(sm.m_level_vertex_id)
            local distance = pos:distance_to(actor:position())
            local err = distance >= dist and distance - dist or (dist - distance) * 3
            if not best_err or err < best_err then best, best_err, name = pos, err, smart_name end
        end
    end
    return best, best:distance_to(actor:position()), name
end

-- Extra creatures 40 m ahead of the host, in three groups, kept topped up to STRESS alive.
local GROUPS = {
    { "sim_default_bandit_2", "sim_default_bandit_3" },
    { "sim_default_duty_2",   "sim_default_duty_3" },
    { "dog_normal", "pseudodog_normal", "flesh_normal", "boar_normal" },
}

-- File scope: solo(t) and host(t) share one VM until the first level change.
local stress = { ids = {}, spawned = 0 }

local function stress_centers()
    local actor = db.actor
    local fwd = flat(actor:direction())
    local _, mid = grid_walk(actor:level_vertex_id(), fwd, 40)
    local side = vector():set(-fwd.z, 0, fwd.x)
    local centers = {}
    for group_index, off in ipairs({ -25, 25, 0 }) do
        local _, vertex = grid_walk(mid, off < 0 and vector():set(-side.x, 0, -side.z) or side, math.abs(off))
        centers[group_index] = vertex
    end
    return centers
end

local function stress_alive()
    local count = 0
    for _, id in ipairs(stress.ids) do
        local se = alife():object(id)
        if se and se:alive() then count = count + 1 end
    end
    return count
end

local function stress_top_up()
    for _ = stress_alive() + 1, STRESS do
        if stress.spawned >= 4 * STRESS then return end
        stress.spawned = stress.spawned + 1
        local group_index = (stress.spawned - 1) % #GROUPS + 1
        local sec = GROUPS[group_index][math.random(#GROUPS[group_index])]
        if ini_sys:section_exist(sec) then
            local pos, vertex = grid_walk(stress.centers[group_index], rotated(vector():set(1, 0, 0), math.random(0, 359)), math.random(2, 15))
            local se = alife_create(sec, pos, vertex, db.actor:game_vertex_id())
            if se then stress.ids[#stress.ids + 1] = se.id end
        end
    end
end

-- Waits sec, topping the creatures up every 5 s while they can be (the home level, same VM).
local function stress_wait(t, sec)
    for _ = 1, math.ceil(sec / 5) do
        if stress.centers then stress_top_up() end
        t.wait(5)
    end
end

local function stress_release(t)
    local sim, count = alife(), 0
    for _, id in ipairs(stress.ids) do
        local se = sim:object(id)
        if se then sim:release(se, true); count = count + 1 end
    end
    t.log("stress: released " .. count .. " of " .. #stress.ids)
end

local function peer_nick()
    local players = XrrPlayers()
    for i = 1, players:GetPeerCount() do
        if not players:IsPeerHostAt(i) then return players:GetPeerNicknameAt(i) end
    end
end

-- One measure point: an Optick capture the script takes on request, the host's own frames
-- over the same window, and the peer's when one is in.
local function measure(t, name, ctl)
    local req = logs_path("xrr_prof_req_" .. RUN .. "_" .. name)
    local started = logs_path("xrr_prof_started_" .. RUN .. "_" .. name)
    local done = logs_path("xrr_prof_done_" .. RUN .. "_" .. name)
    local file = io.open(req, "w"); file:write(name); file:close()
    t.wait_until(function() return exists(started) end, 60, "the capture of " .. name .. " to start")
    if ctl then ctl.send("measure|" .. name) end
    local count, mean, worst = frame_stats(t, WINDOW)
    t.log(string.format("MEASURE %s host frames %d mean %.2f ms worst %d ms creatures %d lua_heap_kb %d",
                        name, count, mean, worst, creatures_online(), collectgarbage("count")))
    t.wait_until(function() return exists(done) end, 240, "the capture of " .. name .. " to be saved")
    if ctl then
        ctl.wait_ack(120)
        t.log("MEASURE " .. name .. " peer " .. XrrPlayers():GetPeerVarOf(ctl.nick, RES))
    end
end

-- Host -> peer commands, each acknowledged by its sequence number.
local function peer_control(t)
    local players, nick = XrrPlayers(), nil
    t.wait_until(function() nick = peer_nick() return nick ~= nil and nick ~= "" end, 120, "the peer's name")
    local seq = 0
    local ctl = { nick = nick }
    function ctl.send(cmd)
        seq = seq + 1
        players:SetPeerVarOf(nick, PHASE, seq .. "|" .. cmd)
    end
    function ctl.wait_ack(sec)
        t.wait_until(function() return players:GetPeerVarOf(nick, ACK) == tostring(seq) end, sec, "the peer's ack " .. seq)
    end
    function ctl.clear()
        for _, key in ipairs({ PHASE, ACK, RES }) do players:SetPeerVarOf(nick, key, "") end
    end
    ctl.clear()
    return ctl
end

local function place_peer(t, ctl, dist)
    local spot, distance, where = spot_at(dist)
    local face = flat(vector():set(db.actor:position().x - spot.x, 0, db.actor:position().z - spot.z))
    ctl.send(string.format("go|%.2f,%.2f,%.2f,%.3f,%.3f", spot.x, spot.y, spot.z, face.x, face.z))
    ctl.wait_ack(60)
    t.log(string.format("peer placed %.0f m from the host (asked %d) at %s", distance, dist, where))
end

local function change_level(t, state, pos, lvid, gvid, label)
    state.changed_at = tostring(time_global())
    state.ids = table.concat(stress.ids, ",")
    write_state(state)
    t.log("changing level for " .. label)
    ChangeLevel(pos, lvid, gvid, vector():set(0, 0, 0))
    t.wait(1e6)   -- this VM dies with the load
end

-- The run is minutes long among fighting creatures. g_god exists only with -dbg (GAMMA's MO2
-- profile passes it); a role that cannot be made immune says so in its log.
local function god_mode(t)
    t.cmd("g_god on")
    local ok, on = pcall(function() return get_console():get_bool("g_god") end)
    t.log("god mode " .. ((ok and on) and "on" or "NOT available"))
end

local function arrival(t, state, ctl, name)
    t.log(string.format("ARRIVAL %s on %s: %.1f s from the level change to the peer joined",
                        name, level.name(), (time_global() - tonumber(state.changed_at)) / 1000))
    measure(t, name, ctl)
end

return {
    save         = "test_place",
    timeout      = 900,
    join_timeout = 600,

    solo = function(t)
        god_mode(t)
        if read_state().step then return end   -- a later level entry: P0 was taken on the first
        local actor = db.actor
        local state = {
            step = "coop",
            home_level = level.name(),
            home = string.format("%.2f,%.2f,%.2f,%d,%d", actor:position().x, actor:position().y, actor:position().z,
                                 actor:level_vertex_id(), actor:game_vertex_id()),
        }
        stress.centers = stress_centers()
        stress_wait(t, SETTLE)
        t.log(string.format("stress: %d alive near the host on %s", stress_alive(), level.name()))
        measure(t, "P0_solo", nil)
        state.ids = table.concat(stress.ids, ",")
        write_state(state)
    end,

    host = function(t)
        local state = read_state()
        if #stress.ids == 0 then
            for id in (state.ids or ""):gmatch("%d+") do stress.ids[#stress.ids + 1] = tonumber(id) end
        end
        local ctl = peer_control(t)

        if state.step == "coop" then
            for _, ph in ipairs({ { "P1_near", 4 }, { "P2_150m", 150 }, { "P3_far", 600 } }) do
                place_peer(t, ctl, ph[2])
                stress_wait(t, SETTLE)
                measure(t, ph[1], ctl)
            end
            ctl.clear()
            local smart = SIMBOARD.smarts_by_names[AWAY]
            local se = smart and alife_object(smart.id)
            if not se then return t.fail("no " .. AWAY .. " smart terrain") end
            state.step = "away"
            change_level(t, state, se.position, se.m_level_vertex_id, se.m_game_vertex_id, "P4a")
        elseif state.step == "away" then
            arrival(t, state, ctl, "P4a_arrive_" .. level.name())
            ctl.clear()
            t.wait(SETTLE)
            local x, y, z, lvid, gvid = state.home:match("^([^,]+),([^,]+),([^,]+),(%d+),(%d+)$")
            state.step = "back"
            change_level(t, state, vector():set(tonumber(x), tonumber(y), tonumber(z)), tonumber(lvid), tonumber(gvid), "P4b")
        elseif state.step == "back" then
            t.check(level.name() == state.home_level, "back on the home level", level.name())
            arrival(t, state, ctl, "P4b_arrive_" .. level.name())
            stress_release(t)
            ctl.send("done")
            ctl.wait_ack(60)
            ctl.clear()
            write_state({})
        else
            t.fail("no profile state: " .. STATE)
        end
    end,

    peer = function(t)
        god_mode(t)
        local players, seen = XrrPlayers(), ""
        while true do
            local phase_var
            t.wait_until(function() phase_var = players:GetPeerVar(PHASE) return phase_var ~= "" and phase_var ~= seen end, 900, "the host's next step")
            seen = phase_var
            local seq, cmd, arg = phase_var:match("^(%d+)|(%a+)|?(.*)$")
            if cmd == "done" then
                players:SetPeerVar(ACK, seq)
                break
            elseif cmd == "go" then
                local x, y, z, fx, fz = arg:match("^([^,]+),([^,]+),([^,]+),([^,]+),([^,]+)$")
                db.actor:set_actor_position(vector():set(tonumber(x), tonumber(y), tonumber(z)))
                db.actor:set_actor_direction(-vector():set(tonumber(fx), 0, tonumber(fz)):getH())
                t.wait(2)
            elseif cmd == "measure" then
                local count, mean, worst = frame_stats(t, WINDOW)
                local res = string.format("%s|frames %d|mean %.2f ms|worst %d ms|creatures %d|lua_heap_kb %d",
                                          arg, count, mean, worst, creatures_online(), collectgarbage("count"))
                t.log("MEASURE " .. res)
                players:SetPeerVar(RES, res)
            end
            players:SetPeerVar(ACK, seq)
        end
    end,
}

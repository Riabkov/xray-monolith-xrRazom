-- NPC stream measurement at the Great Swamp pump station (elsewhere, a smart terrain on
-- the host's level). The host stays where the save leaves it; every peer stands about
-- SPOT_DIST from the smart facing it, first unzoomed, then zoomed through its binoculars
-- (or weapon). Checks nothing about smoothness: the run exists for the [xrr-stats] lines.
local PUMP_SMART = "mar_smart_terrain_5_8"
local SPOT_DIST  = 120
local PHASE_SEC  = 65
local PHASE = "xrr_t_stream_phase"   -- host -> peer: "x,y,z,fx,fz|noz" / "...|zoom" / "done"
local ACK   = "xrr_t_stream_ack"     -- peer -> host: the phase it entered, or "nozoom:<why>"

-- Every joined peer's nickname, or nil until each one has a name.
local function peer_nicks()
    local players, nicks = XrrPlayers(), {}
    for i = 1, players:GetPeerCount() do
        if not players:IsPeerHostAt(i) then
            local nickname = players:GetPeerNicknameAt(i)
            if nickname == "" then return nil end
            nicks[#nicks + 1] = nickname
        end
    end
    return #nicks > 0 and nicks or nil
end

-- Walks the AI grid, so the spot is reachable ground whatever the terrain height.
local function grid_walk(vid, dir, dist)
    local vertex = level.vertex_in_direction(vid, dir, dist)
    return level.vertex_position(vertex), vertex
end

local function rotated(dir, deg)
    local radians = math.rad(deg)
    local cosine, sine = math.cos(radians), math.sin(radians)
    return vector():set(dir.x * cosine - dir.z * sine, 0, dir.x * sine + dir.z * cosine)
end

-- smarts_by_names spans every level.
local function on_this_level(sm)
    local gg = game_graph()
    return gg:vertex(sm.m_game_vertex_id):level_id() == gg:vertex(db.actor:game_vertex_id()):level_id()
end

local function population(sm)
    local count = 0
    for _ in pairs(sm.npc_info or {}) do count = count + 1 end
    return count
end

-- Off the Great Swamp (a GAMMA -Save fixture): this level's smart terrains, populated
-- ones first, then nearest the host.
local function level_smarts(pos)
    local list = {}
    for _, sm in pairs(SIMBOARD.smarts_by_names) do
        if on_this_level(sm) then
            list[#list + 1] = { sm = sm, pop = population(sm), d = sm.position:distance_to(pos) }
        end
    end
    table.sort(list, function(first, second)
        if (first.pop > 0) ~= (second.pop > 0) then return first.pop > 0 end
        return first.d < second.d
    end)
    return list
end

-- test.ps1 -ExtraArgs "-xrr_stress N": the host holds N creatures fighting in the peers'
-- 100-200 m band (idle ones send almost nothing), and releases them, corpses too, at the end.
local STRESS = tonumber(command_line():match("%-xrr_stress%s+(%d+)")) or 0
local STRESS_GROUPS = {
    { "sim_default_bandit_2", "sim_default_bandit_3" },
    { "sim_default_duty_2",   "sim_default_duty_3" },
    { "dog_normal", "pseudodog_normal", "flesh_normal", "boar_normal" },
}

-- Groups at the far side of the smart from the peers, the stalkers 50 m apart and the
-- mutants between them, each creature scattered over the grid around its group.
local function stress_new(sm, dir)
    local side = vector():set(-dir.z, 0, dir.x)
    local _, far_v = grid_walk(sm.m_level_vertex_id, vector():set(-dir.x, 0, -dir.z), 40)
    local stress = { sm = sm, dir = dir, ids = {}, centers = {}, spawned = 0 }
    for group, off in ipairs({ -25, 25, 0 }) do
        local _, vertex = grid_walk(far_v, off < 0 and vector():set(-side.x, 0, -side.z) or side, math.abs(off))
        stress.centers[group] = vertex
    end
    return stress
end

local function stress_alive(stress)
    local sim, count = alife(), 0
    for _, id in ipairs(stress.ids) do
        local se = sim:object(id)
        if se and se:alive() then count = count + 1 end
    end
    return count
end

-- Fights end in seconds, so the load is held by replacing the dead, up to 4x STRESS.
local function stress_top_up(stress)
    for _ = stress_alive(stress) + 1, STRESS do
        if stress.spawned >= 4 * STRESS then return end
        stress.spawned = stress.spawned + 1
        local group = (stress.spawned - 1) % #STRESS_GROUPS + 1
        local secs = STRESS_GROUPS[group]
        local sec = secs[math.random(#secs)]
        if ini_sys:section_exist(sec) then
            local pos, vertex = grid_walk(stress.centers[group], rotated(stress.dir, math.random(0, 359)), math.random(2, 15))
            local se = alife_create(sec, pos, vertex, stress.sm.m_game_vertex_id)
            if se then stress.ids[#stress.ids + 1] = se.id end
        end
    end
end

-- Waits sec, topping the creatures up every 5 s when stressing.
local function stress_wait(t, stress, sec)
    if not stress then return t.wait(sec) end
    for _ = 1, math.ceil(sec / 5) do
        stress_top_up(stress)
        t.wait(5)
    end
    t.log(string.format("stress: %d alive, %d spawned so far", stress_alive(stress), stress.spawned))
end

local function stress_release(t, stress)
    local sim, left = alife(), 0
    for _, id in ipairs(stress.ids) do
        local se = sim:object(id)
        if se then
            if se:alive() then left = left + 1 end
            sim:release(se, true)
        end
    end
    t.log(string.format("stress: released %d, %d still alive", #stress.ids, left))
end

local function zoom_key() return bind_to_dik(key_bindings.kWPN_ZOOM) end

-- The base save has no peer record, so the peer's first join stops at character
-- creation. That run saves FIXTURE right after the join; its .xrr_peers sidecar
-- carries the record, and every later run loads it instead.
local BASE_SAVE = "pumpstation debug accepted"
local FIXTURE   = "xrr_test_pump"
local function have_fixture()
    local file = io.open(getFS():update_path("$game_saves$", "") .. FIXTURE .. ".xrr_peers", "rb")
    if file then file:close() end
    return file ~= nil
end
local LOADED = have_fixture() and FIXTURE or BASE_SAVE

return {
    save    = LOADED,
    timeout = 480,

    host = function(t)
        local players = XrrPlayers()
        local nicks
        t.cmd("xrr_perf_probe 1")   -- [xrr-frame] lines: the host frame-time gate
        t.wait_until(function() nicks = peer_nicks() return nicks end, 120, "the peers' avatars")
        t.log("peers: " .. table.concat(nicks, ", "))
        if LOADED ~= FIXTURE then
            t.cmd("save " .. FIXTURE)
            t.wait(2)
            t.check(have_fixture(), "fixture save written with its peer sidecar", FIXTURE)
        end

        local hp = db.actor:position()
        local cands = {}
        local pump_sm = SIMBOARD.smarts_by_names[PUMP_SMART]
        if pump_sm and on_this_level(pump_sm) then
            cands[1] = { sm = pump_sm, pop = population(pump_sm) }
        else
            cands = level_smarts(hp)
        end

        -- The first smart terrain, and bearing off the host's line, whose grid walk
        -- gets at least 80 m out.
        local sm, pump, dir, base, base_v
        for _, candidate in ipairs(cands) do
            local at = candidate.sm.position
            local reach = 0
            local line = vector():set(hp.x - at.x, 0, hp.z - at.z)
            if line:magnitude() < 1 then line = vector():set(1, 0, 0) end
            line:normalize()
            for _, deg in ipairs({ 0, 30, -30, 60, -60, 90, -90, 135, -135, 180 }) do
                local spot, vertex = grid_walk(candidate.sm.m_level_vertex_id, rotated(line, deg), SPOT_DIST)
                reach = math.max(reach, spot:distance_to(at))
                if spot:distance_to(at) >= SPOT_DIST - 40 then
                    sm, pump, dir, base, base_v = candidate.sm, at, rotated(line, deg), spot, vertex
                    break
                end
            end
            if sm then
                t.log(string.format("host at %.1f %.1f %.1f, %.0f m from %s (%d npcs) on %s",
                                    hp.x, hp.y, hp.z, hp:distance_to(pump), sm:name(), candidate.pop, level.name()))
                break
            end
            t.log(string.format("%s: the longest grid walk reached %.0f m", candidate.sm:name(), reach))
        end
        if not sm then
            t.log(string.format("%d candidates; %s %s", #cands, PUMP_SMART,
                                pump_sm and (on_this_level(pump_sm) and "is on this level" or "is on another level")
                                or "is not on the sim board"))
            return t.fail("no smart terrain on " .. level.name() .. " with an 80 m grid spot")
        end

        -- Peers stand side by side, 4 m apart across the line to the smart terrain.
        local side = vector():set(-dir.z, 0, dir.x)
        local heads = {}
        for i, nick in ipairs(nicks) do
            local spot = i == 1 and base or grid_walk(base_v, side, (i - 1) * 4)
            local face = vector():set(pump.x - spot.x, 0, pump.z - spot.z):normalize()
            t.log(string.format("%s spot %.1f %.1f %.1f, %.0f m from %s", nick, spot.x, spot.y, spot.z,
                                spot:distance_to(pump), sm:name()))
            heads[nick] = string.format("%.2f,%.2f,%.2f,%.3f,%.3f", spot.x, spot.y, spot.z, face.x, face.z)
        end

        local stress
        if STRESS > 0 then
            stress = stress_new(sm, dir)
            stress_wait(t, stress, 20)   -- online, and engaged
        end

        for _, ph in ipairs({ "noz", "zoom" }) do
            for _, nick in ipairs(nicks) do players:SetPeerVarOf(nick, PHASE, heads[nick] .. "|" .. ph) end
            for _, nick in ipairs(nicks) do
                t.wait_until(function()
                    local answer = players:GetPeerVarOf(nick, ACK)
                    return answer == ph or answer:find("^nozoom")
                end, 30, nick .. " to enter " .. ph)
                t.log("PHASE " .. ph .. " " .. nick .. " ack " .. players:GetPeerVarOf(nick, ACK))
            end
            t.log("PHASE " .. ph .. " begin")
            stress_wait(t, stress, PHASE_SEC)
            t.log("PHASE " .. ph .. " end")
        end
        if stress then stress_release(t, stress) end
        for _, nick in ipairs(nicks) do players:SetPeerVarOf(nick, PHASE, "done") end
        t.wait(2)
        for _, nick in ipairs(nicks) do
            players:SetPeerVarOf(nick, PHASE, "")
            players:SetPeerVarOf(nick, ACK, "")
        end
    end,

    peer = function(t)
        local players = XrrPlayers()
        local seen = ""
        while true do
            local message
            t.wait_until(function() message = players:GetPeerVar(PHASE) return message ~= "" and message ~= seen end,
                         180, "the host's next phase")
            seen = message
            if message == "done" then break end

            local x, y, z, fx, fz, ph = message:match("^([^,]+),([^,]+),([^,]+),([^,]+),([^|]+)|(%a+)$")
            local spot = vector():set(tonumber(x), tonumber(y), tonumber(z))
            local face = vector():set(tonumber(fx), 0, tonumber(fz))
            db.actor:set_actor_position(spot)
            db.actor:set_actor_direction(-face:getH())
            t.wait(2)

            local ack = ph
            if ph == "zoom" then
                local item
                for _, slot in ipairs({ 5, 3, 2 }) do
                    if db.actor:item_in_slot(slot) then
                        db.actor:activate_slot(slot)
                        t.wait(2.5)
                        item = db.actor:active_item()
                        if item then break end
                    end
                end
                if item then
                    level.press_action(zoom_key())
                    t.log("zoom on " .. item:section())
                else
                    ack = "nozoom:no weapon or binoculars"
                end
            end
            players:SetPeerVar(ACK, ack)
            t.log("PHASE " .. ph .. " at " .. string.format("%.1f %.1f %.1f", db.actor:position().x,
                  db.actor:position().y, db.actor:position().z))
        end
        level.release_action(zoom_key())
    end,
}

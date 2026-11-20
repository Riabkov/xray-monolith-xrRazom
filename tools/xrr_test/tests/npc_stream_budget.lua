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
    local p, nicks = XrrPlayers(), {}
    for i = 1, p:GetPeerCount() do
        if not p:IsPeerHostAt(i) then
            local n = p:GetPeerNicknameAt(i)
            if n == "" then return nil end
            nicks[#nicks + 1] = n
        end
    end
    return #nicks > 0 and nicks or nil
end

-- Walks the AI grid, so the spot is reachable ground whatever the terrain height.
local function grid_walk(vid, dir, dist)
    local v = level.vertex_in_direction(vid, dir, dist)
    return level.vertex_position(v), v
end

local function rotated(dir, deg)
    local r = math.rad(deg)
    local c, s = math.cos(r), math.sin(r)
    return vector():set(dir.x * c - dir.z * s, 0, dir.x * s + dir.z * c)
end

-- smarts_by_names spans every level.
local function on_this_level(sm)
    local gg = game_graph()
    return gg:vertex(sm.m_game_vertex_id):level_id() == gg:vertex(db.actor:game_vertex_id()):level_id()
end

local function population(sm)
    local n = 0
    for _ in pairs(sm.npc_info or {}) do n = n + 1 end
    return n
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
    table.sort(list, function(a, b)
        if (a.pop > 0) ~= (b.pop > 0) then return a.pop > 0 end
        return a.d < b.d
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
    local s = { sm = sm, dir = dir, ids = {}, centers = {}, spawned = 0 }
    for g, off in ipairs({ -25, 25, 0 }) do
        local _, v = grid_walk(far_v, off < 0 and vector():set(-side.x, 0, -side.z) or side, math.abs(off))
        s.centers[g] = v
    end
    return s
end

local function stress_alive(s)
    local sim, n = alife(), 0
    for _, id in ipairs(s.ids) do
        local se = sim:object(id)
        if se and se:alive() then n = n + 1 end
    end
    return n
end

-- Fights end in seconds, so the load is held by replacing the dead, up to 4x STRESS.
local function stress_top_up(s)
    for _ = stress_alive(s) + 1, STRESS do
        if s.spawned >= 4 * STRESS then return end
        s.spawned = s.spawned + 1
        local g = (s.spawned - 1) % #STRESS_GROUPS + 1
        local secs = STRESS_GROUPS[g]
        local sec = secs[math.random(#secs)]
        if ini_sys:section_exist(sec) then
            local pos, v = grid_walk(s.centers[g], rotated(s.dir, math.random(0, 359)), math.random(2, 15))
            local se = alife_create(sec, pos, v, s.sm.m_game_vertex_id)
            if se then s.ids[#s.ids + 1] = se.id end
        end
    end
end

-- Waits sec, topping the creatures up every 5 s when stressing.
local function stress_wait(t, s, sec)
    if not s then return t.wait(sec) end
    for _ = 1, math.ceil(sec / 5) do
        stress_top_up(s)
        t.wait(5)
    end
    t.log(string.format("stress: %d alive, %d spawned so far", stress_alive(s), s.spawned))
end

local function stress_release(t, s)
    local sim, left = alife(), 0
    for _, id in ipairs(s.ids) do
        local se = sim:object(id)
        if se then
            if se:alive() then left = left + 1 end
            sim:release(se, true)
        end
    end
    t.log(string.format("stress: released %d, %d still alive", #s.ids, left))
end

local function zoom_key() return bind_to_dik(key_bindings.kWPN_ZOOM) end

-- The base save has no peer record, so the peer's first join stops at character
-- creation. That run saves FIXTURE right after the join; its .xrr_peers sidecar
-- carries the record, and every later run loads it instead.
local BASE_SAVE = "pumpstation debug accepted"
local FIXTURE   = "xrr_test_pump"
local function have_fixture()
    local f = io.open(getFS():update_path("$game_saves$", "") .. FIXTURE .. ".xrr_peers", "rb")
    if f then f:close() end
    return f ~= nil
end
local LOADED = have_fixture() and FIXTURE or BASE_SAVE

return {
    save    = LOADED,
    timeout = 480,

    host = function(t)
        local p = XrrPlayers()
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
        for _, c in ipairs(cands) do
            local at = c.sm.position
            local reach = 0
            local line = vector():set(hp.x - at.x, 0, hp.z - at.z)
            if line:magnitude() < 1 then line = vector():set(1, 0, 0) end
            line:normalize()
            for _, deg in ipairs({ 0, 30, -30, 60, -60, 90, -90, 135, -135, 180 }) do
                local spot, v = grid_walk(c.sm.m_level_vertex_id, rotated(line, deg), SPOT_DIST)
                reach = math.max(reach, spot:distance_to(at))
                if spot:distance_to(at) >= SPOT_DIST - 40 then
                    sm, pump, dir, base, base_v = c.sm, at, rotated(line, deg), spot, v
                    break
                end
            end
            if sm then
                t.log(string.format("host at %.1f %.1f %.1f, %.0f m from %s (%d npcs) on %s",
                                    hp.x, hp.y, hp.z, hp:distance_to(pump), sm:name(), c.pop, level.name()))
                break
            end
            t.log(string.format("%s: the longest grid walk reached %.0f m", c.sm:name(), reach))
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
            for _, nick in ipairs(nicks) do p:SetPeerVarOf(nick, PHASE, heads[nick] .. "|" .. ph) end
            for _, nick in ipairs(nicks) do
                t.wait_until(function()
                    local a = p:GetPeerVarOf(nick, ACK)
                    return a == ph or a:find("^nozoom")
                end, 30, nick .. " to enter " .. ph)
                t.log("PHASE " .. ph .. " " .. nick .. " ack " .. p:GetPeerVarOf(nick, ACK))
            end
            t.log("PHASE " .. ph .. " begin")
            stress_wait(t, stress, PHASE_SEC)
            t.log("PHASE " .. ph .. " end")
        end
        if stress then stress_release(t, stress) end
        for _, nick in ipairs(nicks) do p:SetPeerVarOf(nick, PHASE, "done") end
        t.wait(2)
        for _, nick in ipairs(nicks) do
            p:SetPeerVarOf(nick, PHASE, "")
            p:SetPeerVarOf(nick, ACK, "")
        end
    end,

    peer = function(t)
        local p = XrrPlayers()
        local seen = ""
        while true do
            local v
            t.wait_until(function() v = p:GetPeerVar(PHASE) return v ~= "" and v ~= seen end,
                         180, "the host's next phase")
            seen = v
            if v == "done" then break end

            local x, y, z, fx, fz, ph = v:match("^([^,]+),([^,]+),([^,]+),([^,]+),([^|]+)|(%a+)$")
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
            p:SetPeerVar(ACK, ack)
            t.log("PHASE " .. ph .. " at " .. string.format("%.1f %.1f %.1f", db.actor:position().x,
                  db.actor:position().y, db.actor:position().z))
        end
        level.release_action(zoom_key())
    end,
}

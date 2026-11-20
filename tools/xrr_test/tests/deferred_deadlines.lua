-- Host + peer: deferred queues under slow frames
-- (docs/designs/ids/xrr_deferred_queue_deadlines.md). Run with -Peer.
--   gear     the peer's avatar got its real inventory on the host (materialize)
--   live     a role spot on an online NPC reaches the peer, and its removal
--   pending  a role spot added while the NPC is offline waits on the peer for over
--            30 s of wall clock in few frames (the peer burns ~0.5 s per frame), then
--            lands when the NPC comes online
--   cancel   a role spot added and removed while the NPC is offline never appears
--   logs     neither side logged a deadline drop
local PHASE  = "xrr_dd_phase"    -- host -> peer: "<name>|<payload>"
local RESULT = "xrr_dd_result"   -- peer -> host: "<name>|ok" or "<name>|fail"
local SQUAD_SECTION = "stalker_sim_squad_novice_3_4"
local SPOT_KEEP   = "ui_pda2_trader_location"
local SPOT_CANCEL = "ui_pda2_mechanic_location"
local PENDING_MS  = 36000   -- past the role spot's 30 s
local BURN_MS     = 500

local DROP_LINES = {
    "gave up on role",
    "PeerGrenade timeout",
    "still waiting after",
    "mirror online stopped waiting",
    "mirror claim gave up",
    "mutation gave up",
    "this is a divergence",
    "chain-window create",
    "released before it came online",
}

local function obj(id) return id and level.object_by_id(id) end

local function split_ids(text)
    local ids = {}
    for digits in (text or ""):gmatch("%d+") do ids[#ids + 1] = tonumber(digits) end
    return ids
end

local function peer_nick_and_avatar()
    local players = XrrPlayers()
    for i = 1, players:GetPeerCount() do
        if not players:IsPeerHostAt(i) then return players:GetPeerNicknameAt(i), players:GetPeerLocalIdAt(i) end
    end
end

local function host_avatar()
    local players = XrrPlayers()
    for i = 1, players:GetPeerCount() do
        if players:IsPeerHostAt(i) then return players:GetPeerLocalIdAt(i) end
    end
end

local function member_ids(squad)
    local ids = {}
    for member in squad:squad_members() do ids[#ids + 1] = member.id end
    table.sort(ids)
    return ids
end

-- The nearest smart terrain on this level at least `dist` metres from `from`: a
-- straight-line probe stops at the first wall.
local function far_point(from_obj, dist)
    local gg = game_graph()
    local here = gg:vertex(from_obj:game_vertex_id()):level_id()
    local best, best_d
    for id in pairs(SIMBOARD.smarts) do
        local se = alife_object(id)
        if se and gg:vertex(se.m_game_vertex_id):level_id() == here then
            local pos = level.vertex_position(se.m_level_vertex_id)
            local distance = pos:distance_to(from_obj:position())
            if distance >= dist and (not best_d or distance < best_d) then best, best_d = pos, distance end
        end
    end
    return best
end

-- flush() only asks the logger thread; the wait lets it write before the read. The
-- file is named for the Windows user at startup; user_name() can change later.
local function log_lines(t)
    flush()
    t.wait(1)
    local file = io.open(getFS():update_path("$logs$", "xray_" .. (os.getenv("USERNAME") or user_name()) .. ".log"), "r")
    if not file then return {} end
    local out = {}
    for line in file:lines() do out[#out + 1] = line end
    file:close()
    return out
end

local function check_no_drops(t, lines)
    for _, needle in ipairs(DROP_LINES) do
        local hit
        for _, line in ipairs(lines) do
            if line:find("[xrRazom]", 1, true) and line:find(needle, 1, true) then hit = line break end
        end
        t.check(hit == nil, "logs: no '" .. needle .. "'", hit)
    end
end

local function has_spot(id, spot) return level.map_has_object_spot(id, spot) ~= 0 end

-- One frame that lasts at least `ms`.
local function burn(ms)
    local t0 = os.clock()
    while (os.clock() - t0) * 1000 < ms do end
end

-- Host

local function host_phase(t, nick, name, payload, timeout)
    local players = XrrPlayers()
    players:SetPeerVarOf(nick, RESULT, "")
    players:SetPeerVarOf(nick, PHASE, name .. "|" .. (payload or ""))
    t.wait_until(function()
        return players:GetPeerVarOf(nick, RESULT):find("^" .. name .. "|") ~= nil
    end, timeout or 90, "the peer's verdict on " .. name)
    local verdict = players:GetPeerVarOf(nick, RESULT)
    t.check(verdict == name .. "|ok", "peer: " .. name, verdict)
end

-- Peer

-- each_poll runs once per frame while waiting.
local function peer_wait_phase(t, name, timeout, each_poll)
    local payload
    t.wait_until(function()
        if each_poll then each_poll() end
        local phase_var = XrrPlayers():GetPeerVar(PHASE)
        local phase_name, rest = phase_var:match("^([^|]+)|(.*)$")
        if phase_name == name then payload = rest return true end
        return false
    end, timeout or 180, "the host's " .. name .. " phase")
    return payload
end

local function peer_report(name, ok)
    XrrPlayers():SetPeerVar(RESULT, name .. "|" .. (ok and "ok" or "fail"))
end

return {
    save    = "29",
    timeout = 900,

    host = function(t)
        local players = XrrPlayers()
        local nick, avatar
        t.wait_until(function()
            nick, avatar = peer_nick_and_avatar()
            local object = obj(avatar)
            return object and t.flat_distance(object:position(), db.actor:position()) < 15
        end, 120, "the peer's avatar next to the host")

        -- gear: the materialize ran for this avatar.
        do
            local needle, landed = "avatar " .. avatar .. " (", false
            for _, line in ipairs(log_lines(t)) do
                if line:find(needle, 1, true) and line:find("given a real inventory", 1, true) then landed = true end
            end
            t.check(landed, "gear: the avatar was given a real inventory")
        end

        local actor = db.actor
        local lvid = level.vertex_in_direction(actor:level_vertex_id(), actor:direction(), 8)
        local sq = alife_create(SQUAD_SECTION, level.vertex_position(lvid), lvid, actor:game_vertex_id())
        if not sq then t.fail("squad create failed") end
        sq:create_npc(nil, level.vertex_position(lvid), lvid, actor:game_vertex_id())
        local members = member_ids(sq)
        t.check(#members >= 2, "host squad has two members", tostring(#members))
        t.wait_until(function()
            for _, member_id in ipairs(members) do if not obj(member_id) then return false end end
            return sq.online
        end, 60, "the squad online on the host")
        for _, member_id in ipairs(members) do
            obj(member_id):force_set_goodwill(5000, db.actor)
            obj(member_id):force_set_goodwill(5000, obj(avatar))
        end
        local keep, cancel = members[1], members[2]
        local payload = keep .. "," .. cancel
        host_phase(t, nick, "mirrors", payload)

        -- live: an online NPC, add then remove.
        level.map_add_object_spot(keep, SPOT_KEEP, "")
        host_phase(t, nick, "live_add", payload)
        level.map_remove_object_spot(keep, SPOT_KEEP)
        host_phase(t, nick, "live_remove", payload)

        -- Both players leave; a short switch distance keeps the walk inside the level.
        local switch_was = alife():switch_distance()
        alife():set_switch_distance(40)
        local away = far_point(actor, 120)
        if not away then t.fail("no point 120 m away") end
        local home = vector():set(actor:position())
        local function at(point) return string.format("%f,%f,%f", point.x, point.y, point.z) end
        db.actor:set_actor_position(away)
        host_phase(t, nick, "leave", at(away))
        t.wait_until(function() return not sq.online end, 90, "the squad offline on the host")
        host_phase(t, nick, "offline", payload)

        -- pending + cancel: both adds park on the peer; one is removed again.
        level.map_add_object_spot(keep, SPOT_KEEP, "")
        level.map_add_object_spot(cancel, SPOT_CANCEL, "")
        t.wait(2)
        level.map_remove_object_spot(cancel, SPOT_CANCEL)
        host_phase(t, nick, "slow", payload, 180)

        -- stalker_generic.remove_level_spot clears every role spot of an NPC with no
        -- map_spot of its own as it comes online; that removal would cancel the wait.
        local real_remove = level.map_remove_object_spot
        level.map_remove_object_spot = function(id, spot)
            if id == keep and spot == SPOT_KEEP then return end
            return real_remove(id, spot)
        end
        db.actor:set_actor_position(home)
        t.wait_until(function() return sq.online end, 90, "the squad online again on the host")
        alife():set_switch_distance(switch_was)
        host_phase(t, nick, "landed", payload .. "|" .. at(home), 240)
        level.map_remove_object_spot = real_remove

        level.map_remove_object_spot(keep, SPOT_KEEP)
        sq:remove_squad()
        check_no_drops(t, log_lines(t))
        host_phase(t, nick, "logs", "", 60)

        players:SetPeerVarOf(nick, PHASE, "")
        players:SetPeerVarOf(nick, RESULT, "")
        t.wait(6)
    end,

    peer = function(t)
        local host_avatar_id = host_avatar()
        t.check(host_avatar_id ~= nil, "host avatar found", tostring(host_avatar_id))
        t.cmd("xrr_goto " .. host_avatar_id)

        local function pair(name, timeout)
            local ids = split_ids(peer_wait_phase(t, name, timeout))
            return ids[1], ids[2]
        end
        local function mirrors_up(keep, cancel) return obj(keep) ~= nil and obj(cancel) ~= nil end

        do
            local keep, cancel = pair("mirrors")
            t.wait_until(function() return mirrors_up(keep, cancel) end, 60, "the two member mirrors here")
            peer_report("mirrors", true)
        end

        do
            local keep = pair("live_add")
            t.wait_until(function() return has_spot(keep, SPOT_KEEP) end, 15, "the live role spot here")
            peer_report("live_add", true)
        end

        do
            local keep = pair("live_remove")
            t.wait_until(function() return not has_spot(keep, SPOT_KEEP) end, 15, "the live role spot removed here")
            peer_report("live_remove", true)
        end

        do
            local x, y, z = peer_wait_phase(t, "leave"):match("([^,]+),([^,]+),([^,]+)")
            if x then db.actor:set_actor_position(vector():set(tonumber(x), tonumber(y), tonumber(z))) end
            peer_report("leave", x ~= nil)
        end

        do
            local keep, cancel = pair("offline")
            t.wait_until(function() return not obj(keep) and not obj(cancel) end, 60,
                "the member mirrors gone here")
            peer_report("offline", true)
        end

        -- From here every frame lasts ~0.5 s, until the spot has landed. The slow frames
        -- start before the host's adds, so `frames` counts every frame the entries see.
        local frames = 0
        local function slow_frame() burn(BURN_MS) frames = frames + 1 end
        local ids = split_ids(peer_wait_phase(t, "slow", 180, slow_frame))
        local keep, cancel = ids[1], ids[2]
        local slow_from = time_global()
        t.wait_until(function()
            slow_frame()
            return time_global() - slow_from >= PENDING_MS
        end, 120, "the pending role spot past its 30 s")
        t.log(string.format("slow: %d ms in %d frames", time_global() - slow_from, frames))
        local ok = t.check(not has_spot(keep, SPOT_KEEP) and not obj(keep),
            "pending: the spot is still waiting, its NPC offline")
        peer_report("slow", ok)

        do
            local rest = peer_wait_phase(t, "landed", 120, slow_frame)
            local x, y, z = rest:match("|([^,]+),([^,]+),([^,]+)$")
            if x then db.actor:set_actor_position(vector():set(tonumber(x), tonumber(y), tonumber(z))) end
            local landed = false
            t.wait_until(function()
                slow_frame()
                landed = mirrors_up(keep, cancel) and has_spot(keep, SPOT_KEEP)
                return landed or time_global() - slow_from > PENDING_MS + 150000
            end, 200, "the pending role spot or its last chance")
            t.log(string.format("landed: %d ms and %d frames after it parked", time_global() - slow_from, frames))
            ok = t.check(landed, "pending: the spot landed once its NPC came online",
                "mirrors " .. tostring(mirrors_up(keep, cancel)))
            ok = t.check(frames < 600, "pending: fewer than the 600 frames a give-up needs", tostring(frames)) and ok
            -- The drain runs once a second; a stale marker would be up by now.
            t.wait(5)
            ok = t.check(not has_spot(cancel, SPOT_CANCEL), "cancel: the removed spot never appeared") and ok
            peer_report("landed", ok)
        end

        peer_wait_phase(t, "logs", 120)
        check_no_drops(t, log_lines(t))
        peer_report("logs", true)
        t.wait(6)
    end,
}

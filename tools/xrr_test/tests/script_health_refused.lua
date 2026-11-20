-- Host + peer: a script health write on a mirror is refused on the peer, through both
-- set_health_ex and the health property, with the rate-limited refusal line in the
-- peer's log; on the host the same writes apply to its own creature.
-- The peer writes first, so no host write streams into its "unchanged" check.
local VAR = "xrr_t_hp_id"      -- host -> peer: the stalker's id
local DONE = "xrr_t_hp_done"   -- peer -> host: "1" once the peer's writes are done
local HOST_HP_EX, HOST_HP_PROP = 0.6, 0.7

local function peer_nick_and_avatar()
    local players = XrrPlayers()
    for i = 1, players:GetPeerCount() do
        if not players:IsPeerHostAt(i) then
            return players:GetPeerNicknameAt(i), players:GetPeerLocalIdAt(i)
        end
    end
end

local function host_avatar()
    local players = XrrPlayers()
    for i = 1, players:GetPeerCount() do
        if players:IsPeerHostAt(i) then return players:GetPeerLocalIdAt(i) end
    end
end

-- flush() only asks the logger thread; the wait lets it write before the read.
local function log_lines(t)
    flush()
    t.wait(1)
    local path = getFS():update_path("$logs$", "xray_" .. (os.getenv("USERNAME") or user_name()) .. ".log")
    local file, err = io.open(path, "r")
    if not file then
        t.log("cannot read " .. tostring(path) .. ": " .. tostring(err))
        return {}
    end
    local lines = {}
    for line in file:lines() do lines[#lines + 1] = line end
    file:close()
    return lines
end

local function refusal_logged(lines, from, id)
    local needle = "[xrRazom] script health write on " .. id .. " refused"
    for i = from + 1, #lines do
        if lines[i]:find(needle, 1, true) then return true end
    end
    return false
end

-- A value far from the current one, so a write that went through shows.
local function far_value(current)
    return current > 0.5 and 0.2 or 0.9
end

return {
    save    = "test_place",
    timeout = 240,

    host = function(t)
        local players = XrrPlayers()
        local nick, avatar, id
        t.defer(function()
            if id and alife_object(id) then xrr_release_entity(id) end
            if nick then
                players:SetPeerVarOf(nick, VAR, "")
                players:SetPeerVarOf(nick, DONE, "")
            end
        end)
        t.wait_until(function()
            nick, avatar = peer_nick_and_avatar()
            local avatar_obj = avatar and level.object_by_id(avatar)
            return avatar_obj and t.flat_distance(avatar_obj:position(), db.actor:position()) < 15
        end, 90, "the peer's avatar next to the host")

        local actor = db.actor
        local lvid = level.vertex_in_direction(actor:level_vertex_id(), actor:direction(), 4)
        local se = alife():create("sim_default_stalker_0", level.vertex_position(lvid), lvid, actor:game_vertex_id())
        if not se then t.fail("stalker not created") end
        id = se.id
        t.wait_until(function() return level.object_by_id(id) ~= nil end, 30, "the stalker online")
        local npc = level.object_by_id(id)
        npc:force_set_goodwill(5000, actor)
        npc:force_set_goodwill(5000, level.object_by_id(avatar))

        players:SetPeerVarOf(nick, VAR, tostring(id))
        t.wait_until(function() return players:GetPeerVarOf(nick, DONE) == "1" end, 90, "the peer's writes")

        npc = level.object_by_id(id)
        if not npc then t.fail("the stalker went offline") end
        npc:set_health_ex(HOST_HP_EX)
        t.check(math.abs(npc.health - HOST_HP_EX) < 0.001, "host: set_health_ex applies to its own creature",
                string.format("health %.3f, wrote %.3f", npc.health, HOST_HP_EX))
        npc.health = HOST_HP_PROP
        t.check(math.abs(npc.health - HOST_HP_PROP) < 0.001, "host: the health property applies to its own creature",
                string.format("health %.3f, wrote %.3f", npc.health, HOST_HP_PROP))
        npc:set_health_ex(1)
    end,

    peer = function(t)
        local players = XrrPlayers()
        local host = host_avatar()
        if not host then t.fail("host avatar not found") end
        t.cmd("xrr_goto " .. host)

        local id
        t.wait_until(function()
            id = tonumber(players:GetPeerVar(VAR))
            return id ~= nil
        end, 120, "the host's stalker id")
        t.wait_until(function() return level.object_by_id(id) ~= nil end, 60, "the stalker's mirror online")
        local mirror = level.object_by_id(id)
        local mark = #log_lines(t)

        -- Before and after in one resume: nothing streams in between.
        local before = mirror.health
        local wrote = far_value(before)
        mirror:set_health_ex(wrote)
        local after = mirror.health
        t.check(math.abs(after - before) < 0.0001, "peer: set_health_ex on a mirror is refused",
                string.format("health %.3f -> %.3f, wrote %.3f", before, after, wrote))

        -- The refusal line is rate-limited to one a second.
        t.wait(1.5)
        mirror = level.object_by_id(id)
        if not mirror then t.fail("the mirror went offline") end
        before = mirror.health
        wrote = far_value(before)
        mirror.health = wrote
        after = mirror.health
        t.check(math.abs(after - before) < 0.0001, "peer: the health property on a mirror is refused",
                string.format("health %.3f -> %.3f, wrote %.3f", before, after, wrote))

        local lines = log_lines(t)
        local logged = refusal_logged(lines, mark, id)
        if not logged then
            t.wait(1.5)
            mirror = level.object_by_id(id)
            if mirror then mirror:set_health_ex(far_value(mirror.health)) end
            logged = refusal_logged(log_lines(t), mark, id)
        end
        t.check(logged, "peer: the refusal is logged", "no '[xrRazom] script health write on " .. id .. " refused' line")
        players:SetPeerVar(DONE, "1")
        t.wait(2)
    end,
}

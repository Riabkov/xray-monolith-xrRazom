-- Host + peer: squads as host rows (docs/guides/world_sync_creatures.md#squads).
-- Run with -Peer. The host spawns a stalker squad beside both players and walks it
-- through its edges; the peer checks its record after each one:
--   bulk     every squad the host has online with members is a record on the peer
--   spawn    the squad's online edge creates it, every member linked, host-owned
--   skills   Skills Expansion's trade-start line on a squad member (the old crash)
--   gates    the peer's own release, remove_npc, set_squad_position, teleport refused
--   offline  both players leave: the squad goes offline, members stay linked
--   online   both come back: refreshed online, every member re-linked
--   death    a member dies on the host: unlinked on the peer
--   release  the host removes the squad: released on the peer, nothing left
local PHASE  = "xrr_sq_phase"    -- host -> peer: "<name>|<payload>"
local RESULT = "xrr_sq_result"   -- peer -> host: "<name>|ok" or "<name>|fail"
local SQUAD_SECTION = "stalker_sim_squad_novice_3_4"
local INVALID = 65535

local function obj(id) return id and level.object_by_id(id) end

local function split_ids(text)
    local ids = {}
    for id_text in (text or ""):gmatch("%d+") do ids[#ids + 1] = tonumber(id_text) end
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

-- utjan_skills.get_real_community from Skills Expansion v1.03, unchanged but for the
-- blacklist being a parameter: the trader's own community is blacklisted, so it reads
-- the squad. On a peer with no squad record that index was the trade-start crash.
local function skills_get_real_community(npc, default, blacklisted_comms)
    if not npc then
        return default
    end
    local community = character_community(npc)
    if not blacklisted_comms[community] then
        return community
    end
    local squad_community = get_object_squad(npc):get_squad_community()
    if not blacklisted_comms[squad_community] then
        return squad_community
    else
        return default
    end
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

local function host_online_squads()
    local out = {}
    for id, squad in pairs(SIMBOARD.squads) do
        local se_obj = alife_object(id)
        if se_obj and se_obj.online and se_obj:npc_count() > 0 then out[#out + 1] = id end
    end
    return out
end

-- Peer

local function peer_wait_phase(t, name, timeout)
    local payload
    t.wait_until(function()
        local message = XrrPlayers():GetPeerVar(PHASE)
        local phase_name, rest = message:match("^([^|]+)|(.*)$")
        if phase_name == name then payload = rest return true end
        return false
    end, timeout or 180, "the host's " .. name .. " phase")
    return payload
end

local function peer_report(name, ok)
    XrrPlayers():SetPeerVar(RESULT, name .. "|" .. (ok and "ok" or "fail"))
end

-- The record at sid is a host squad listing exactly `want` (sorted), each linked.
local function check_linked(t, sid, want, what)
    local squad = alife_object(sid)
    local ok = t.check(squad ~= nil, what .. ": squad record held", tostring(sid))
    if not squad then return false end
    ok = t.check(xrr_is_host_owned(sid), what .. ": squad is the host's") and ok
    local have = member_ids(squad)
    ok = t.check(table.concat(have, ",") == table.concat(want, ","), what .. ": member list",
        "have " .. table.concat(have, ",") .. " want " .. table.concat(want, ",")) and ok
    for _, member in ipairs(want) do
        local se = alife_object(member)
        ok = t.check(se and se.group_id == sid, what .. ": member " .. member .. " group_id",
            tostring(se and se.group_id)) and ok
        local object = obj(member)
        if object then
            local member_squad = get_object_squad(object)
            ok = t.check(member_squad and member_squad.id == sid, what .. ": get_object_squad(" .. member .. ")", tostring(member_squad and member_squad.id)) and ok
        end
    end
    ok = t.check(squad:commander_id() == want[1], what .. ": commander", tostring(squad:commander_id())) and ok
    return ok
end

return {
    save    = "test_place",
    timeout = 900,

    host = function(t)
        t.cmd("xrr_rpc_stats 1")
        local players = XrrPlayers()
        local nick, avatar
        t.wait_until(function()
            nick, avatar = peer_nick_and_avatar()
            local object = obj(avatar)
            return object and t.flat_distance(object:position(), db.actor:position()) < 15
        end, 120, "the peer's avatar next to the host")

        -- bulk: the join bulk and the edges since.
        local online = host_online_squads()
        t.log("host has " .. #online .. " online squads with members")
        host_phase(t, nick, "bulk", table.concat(online, ","), 120)

        -- spawn: a fresh squad, its online edge after the join.
        local actor = db.actor
        local lvid = level.vertex_in_direction(actor:level_vertex_id(), actor:direction(), 8)
        local sq = alife_create(SQUAD_SECTION, level.vertex_position(lvid), lvid, actor:game_vertex_id())
        if not sq then t.fail("squad create failed") end
        sq:create_npc(nil, level.vertex_position(lvid), lvid, actor:game_vertex_id())
        local sid = sq.id
        local members = member_ids(sq)
        t.check(#members >= 2, "host squad has members", tostring(#members))
        t.wait_until(function()
            for _, member in ipairs(members) do if not obj(member) then return false end end
            return sq.online
        end, 60, "the squad online on the host")
        for _, member in ipairs(members) do
            obj(member):force_set_goodwill(5000, db.actor)
            obj(member):force_set_goodwill(5000, obj(avatar))
        end
        local payload = sid .. ":" .. table.concat(members, ",")
        host_phase(t, nick, "spawn", payload)
        host_phase(t, nick, "skills", payload)
        host_phase(t, nick, "gates", payload)
        t.check(alife_object(sid) ~= nil and sq:npc_count() == #members,
            "host squad untouched by the peer's refused calls", tostring(sq:npc_count()))

        -- offline: both players leave the squad behind. A short switch distance keeps
        -- the walk inside the level.
        local switch_was = alife():switch_distance()
        alife():set_switch_distance(40)
        local away = far_point(actor, 120)
        if not away then t.fail("no point 120 m away") end
        local home = vector():set(actor:position())
        local function at(pos) return string.format("%f,%f,%f", pos.x, pos.y, pos.z) end
        db.actor:set_actor_position(away)
        host_phase(t, nick, "leave", at(away))
        t.wait_until(function() return not sq.online end, 90, "the squad offline on the host")
        host_phase(t, nick, "offline", payload)

        -- online: both come back.
        db.actor:set_actor_position(home)
        host_phase(t, nick, "return", at(home))
        t.wait_until(function() return sq.online end, 90, "the squad online again on the host")
        alife():set_switch_distance(switch_was)
        host_phase(t, nick, "online", payload)

        -- death: a member other than the commander.
        local victim = members[#members]
        obj(victim):kill(db.actor)
        t.wait_until(function() return sq:npc_count() == #members - 1 end, 20, "the member out of the host squad")
        local left = member_ids(sq)
        host_phase(t, nick, "death", sid .. ":" .. table.concat(left, ",") .. ":" .. victim)

        -- release: the whole squad, members first.
        sq:remove_squad()
        t.wait_until(function() return alife_object(sid) == nil end, 30, "the squad released on the host")
        host_phase(t, nick, "release", payload .. ":" .. victim)

        players:SetPeerVarOf(nick, PHASE, "")
        players:SetPeerVarOf(nick, RESULT, "")
        players:SetPeerVarOf(nick, "xrr_sq_away", "")
        t.wait(6)
    end,

    peer = function(t)
        t.cmd("xrr_rpc_stats 1")
        local host_avatar_id = host_avatar()
        t.check(host_avatar_id ~= nil, "host avatar found", tostring(host_avatar_id))
        t.cmd("xrr_goto " .. host_avatar_id)

        do
            local list = split_ids(peer_wait_phase(t, "bulk", 180))
            local ok, held = true, 0
            for _, sid in ipairs(list) do
                local squad = alife_object(sid)
                if t.check(squad ~= nil and xrr_is_host_owned(sid), "bulk: squad " .. sid .. " held") then
                    held = held + 1
                    ok = t.check(squad:npc_count() > 0, "bulk: squad " .. sid .. " has linked members",
                        tostring(squad:npc_count())) and ok
                    ok = t.check(not (SIMBOARD.squads and SIMBOARD.squads[sid]),
                        "bulk: squad " .. sid .. " stays out of SIMBOARD") and ok
                else
                    ok = false
                end
            end
            t.log("bulk: " .. held .. " of " .. #list .. " host squads held")
            peer_report("bulk", ok)
        end

        local function parse(payload)
            local sid, rest = payload:match("^(%d+):(.*)$")
            local parts = {}
            for part in (rest .. ":"):gmatch("([^:]*):") do parts[#parts + 1] = part end
            return tonumber(sid), split_ids(parts[1]), tonumber(parts[2])
        end

        do
            local sid, members = parse(peer_wait_phase(t, "spawn"))
            t.wait_until(function()
                local squad = alife_object(sid)
                if not (squad and squad:npc_count() == #members) then return false end
                for _, member in ipairs(members) do if not obj(member) then return false end end
                return true
            end, 60, "the squad and its member mirrors here")
            local ok = check_linked(t, sid, members, "spawn")
            ok = t.check(alife_object(sid).online, "spawn: squad online flag mirrors the host's") and ok
            peer_report("spawn", ok)
        end

        do
            local sid, members = parse(peer_wait_phase(t, "skills"))
            local trader = obj(members[1])
            local blacklisted = { trader = true, monster = true, [character_community(trader)] = true }
            local okc, result = pcall(skills_get_real_community, trader, "fallback", blacklisted)
            local ok = t.check(okc, "skills: get_real_community on a squad member did not error", tostring(result))
            local squad_comm = alife_object(sid):get_squad_community()
            local want = blacklisted[squad_comm] and "fallback" or squad_comm
            ok = t.check(okc and result == want, "skills: it reads the squad's community",
                tostring(result) .. " (squad " .. tostring(squad_comm) .. ")") and ok
            peer_report("skills", ok)
        end

        do
            local sid, members = parse(peer_wait_phase(t, "gates"))
            local squad = alife_object(sid)
            local pos_was = vector():set(squad.position)
            local ok = t.check(alife_release(squad) == false and alife_object(sid) ~= nil,
                "gates: alife_release of the host squad refused")
            ok = t.check(alife_release_id(members[1]) == false and alife_object(members[1]) ~= nil,
                "gates: alife_release of a member refused") and ok
            squad:remove_npc(members[1], true)
            ok = t.check(squad:npc_count() == #members and alife_object(members[1]) ~= nil,
                "gates: remove_npc on the host squad is a no-op", tostring(squad:npc_count())) and ok
            squad:set_squad_position(vector():set(pos_was.x + 50, pos_was.y, pos_was.z))
            local far = level.vertex_in_direction(db.actor:level_vertex_id(), vector():set(1, 0, 0), 80)
            alife():teleport_object(sid, db.actor:game_vertex_id(), far, level.vertex_position(far))
            t.wait(2)
            squad = alife_object(sid)
            ok = t.check(squad ~= nil and squad:npc_count() == #members, "gates: squad intact after a teleport") and ok
            for _, member in ipairs(members) do
                local se = alife_object(member)
                ok = t.check(se and se.online, "gates: member " .. member .. " still online") and ok
            end
            local commander = obj(squad:commander_id())
            if commander then
                local distance = squad.position:distance_to(commander:position())
                ok = t.check(distance < 10, "gates: online squad follows its commander", string.format("%.1f m", distance)) and ok
            end
            peer_report("gates", ok)
        end

        local function go(name)
            local x, y, z = peer_wait_phase(t, name):match("([^,]+),([^,]+),([^,]+)")
            if x then db.actor:set_actor_position(vector():set(tonumber(x), tonumber(y), tonumber(z))) end
            peer_report(name, x ~= nil)
        end

        go("leave")
        do
            local sid, members = parse(peer_wait_phase(t, "offline"))
            t.wait_until(function() local squad = alife_object(sid) return squad and not squad.online end, 30,
                "the squad offline here")
            peer_report("offline", check_linked(t, sid, members, "offline"))
        end

        go("return")
        do
            local sid, members = parse(peer_wait_phase(t, "online"))
            t.wait_until(function()
                local squad = alife_object(sid)
                if not (squad and squad.online) then return false end
                for _, member in ipairs(members) do if not obj(member) then return false end end
                return true
            end, 90, "the squad online here again")
            peer_report("online", check_linked(t, sid, members, "online"))
        end

        do
            local sid, left, victim = parse(peer_wait_phase(t, "death"))
            t.wait_until(function()
                local squad = alife_object(sid)
                return squad and squad:npc_count() == #left
            end, 30, "the dead member unlinked here")
            local ok = check_linked(t, sid, left, "death")
            local se = alife_object(victim)
            ok = t.check(not se or se.group_id == INVALID, "death: the corpse names no squad",
                tostring(se and se.group_id)) and ok
            local object = obj(victim)
            ok = t.check(not object or get_object_squad(object) == nil, "death: the corpse has no squad") and ok
            peer_report("death", ok)
        end

        do
            local sid, members, victim = parse(peer_wait_phase(t, "release"))
            t.wait_until(function() return alife_object(sid) == nil end, 30, "the squad released here")
            local ok = t.check(alife_object(sid) == nil, "release: squad record gone")
            t.wait_until(function()
                for _, member in ipairs(members) do
                    if member ~= victim and alife_object(member) then return false end
                end
                return true
            end, 30, "the members released here")
            for _, member in ipairs(members) do
                local se = alife_object(member)
                ok = t.check(not se or se.group_id ~= sid, "release: member " .. member .. " names no squad",
                    tostring(se and se.group_id)) and ok
            end
            peer_report("release", ok)
        end
        t.wait(6)
    end,
}

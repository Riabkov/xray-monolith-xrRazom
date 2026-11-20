-- Host + peer, GAMMA: does G_FLAT's "recruit only this one" dialog show on both sides?
-- Run with -Peer -Gamma. The host spawns a novice squad of its own faction beside both
-- players, relations untouched. Both sides evaluate the dialog's eight preconditions,
-- and the values behind them, for the same squad member; the host checks each
-- precondition agrees and logs both sides' values.
local IDS    = "xrr_irc_ids"    -- host -> peer: member id
local VALUES = "xrr_irc_peer"   -- peer -> host: "k=v;..."

local PRECONDITIONS = {
    { "dialogs_axr_companion", "is_non_story" },
    { "dialogs_axr_companion", "is_not_actor_companion" },
    { "dialogs_axr_companion", "is_actor_friend" },
    { "dialogs_axr_companion", "is_not_hostage_task_giver" },
    { "individually_recruitable_companions", "is_room_for_one_in_actor_squad" },
    { "individually_recruitable_companions", "not_a_one_man_squad" },
    { "individually_recruitable_companions", "get_is_actor_stronger_if_script_is_available" },
    { "tasks_guide", "not_prec_1" },
}

-- character_community -> the faction's squad section prefix
local SQUAD_OF = { dolg = "duty", killer = "merc" }

local function obj(id) return id and level.object_by_id(id) end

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

local function evaluate(npc)
    local out = {}
    for _, pc in ipairs(PRECONDITIONS) do
        local target_module = _G[pc[1]]
        local fn = target_module and target_module[pc[2]]
        local ok, res = pcall(function() return fn and fn(db.actor, npc) end)
        out[pc[2]] = ok and tostring(res and true or false) or ("error:" .. tostring(res))
    end
    out.companions   = tostring(axr_companions.get_companion_count())
    out.cap          = tostring(axr_companions.max_actor_squad_size)
    out.squad_count  = tostring(utils_obj.get_squad_count(npc))
    out.relation     = tostring(npc:relation(db.actor))
    out.goodwill     = tostring(npc:general_goodwill(db.actor))
    out.actor_rank   = tostring(db.actor:character_rank())
    out.npc_rank     = tostring(npc:character_rank())
    out.actor_comm   = tostring(character_community(db.actor))
    out.npc_comm     = tostring(character_community(npc))
    return out
end

local function encode(values)
    local parts = {}
    for k, v in pairs(values) do parts[#parts + 1] = k .. "=" .. v end
    table.sort(parts)
    return table.concat(parts, ";")
end

local function decode(text)
    local values = {}
    for key, value in text:gmatch("([^=;]+)=([^;]*)") do values[key] = value end
    return values
end

return {
    save    = "test_place",
    timeout = 420,

    host = function(t)
        local players = XrrPlayers()
        local nick, avatar
        t.wait_until(function()
            nick, avatar = peer_nick_and_avatar()
            local object = obj(avatar)
            return object and t.flat_distance(object:position(), db.actor:position()) < 15
        end, 120, "the peer's avatar next to the host")

        local faction = character_community(db.actor):gsub("^actor_", "")
        local section = (SQUAD_OF[faction] or faction) .. "_sim_squad_novice"
        if not ini_sys:section_exist(section) then section = "stalker_sim_squad_novice" end
        local actor = db.actor
        local lvid = level.vertex_in_direction(actor:level_vertex_id(), actor:direction(), 8)
        local sq = alife_create(section, level.vertex_position(lvid), lvid, actor:game_vertex_id())
        if not sq then t.fail("squad create failed: " .. section) end
        sq:create_npc(nil, level.vertex_position(lvid), lvid, actor:game_vertex_id())
        local ids = {}
        for member in sq:squad_members() do ids[#ids + 1] = member.id end
        table.sort(ids)
        local id = ids[#ids]
        t.wait_until(function() return obj(id) ~= nil end, 60, "the squad member online")
        t.log(string.format("squad %s (%s), %d members, testing member %d", sq.id, section, #ids, id))

        players:SetPeerVarOf(nick, VALUES, "")
        players:SetPeerVarOf(nick, IDS, tostring(id))
        t.wait_until(function() return players:GetPeerVarOf(nick, VALUES) ~= "" end, 90, "the peer's values")

        -- Every NPC the host flags as a companion: the peer counts these.
        local sim = alife()
        for fid = 1, 65534 do
            local se = sim:object(fid)
            if se and sim:has_info(fid, "npcx_is_companion") then
                t.log(string.format("flagged %d %s: non_task=%s alive=%s online=%s cannot_dismiss=%s",
                    fid, se:section_name(), tostring(axr_companions.non_task_companions[fid] == true),
                    tostring(se.alive and se:alive()), tostring(se.online),
                    tostring(sim:has_info(fid, "npcx_beh_cannot_dismiss"))))
            end
        end

        local host_v, peer_v = evaluate(obj(id)), decode(players:GetPeerVarOf(nick, VALUES))
        t.log("host: " .. encode(host_v))
        t.log("peer: " .. encode(peer_v))
        for _, pc in ipairs(PRECONDITIONS) do
            local name = pc[2]
            t.check(host_v[name] == peer_v[name], name .. " agrees",
                "host=" .. tostring(host_v[name]) .. " peer=" .. tostring(peer_v[name]))
        end

        sq:remove_squad()
        players:SetPeerVarOf(nick, IDS, "")
        players:SetPeerVarOf(nick, VALUES, "")
        t.wait(4)
    end,

    peer = function(t)
        local host_avatar_id = host_avatar()
        t.check(host_avatar_id ~= nil, "host avatar found", tostring(host_avatar_id))
        t.cmd("xrr_goto " .. host_avatar_id)
        local id
        t.wait_until(function()
            id = tonumber(XrrPlayers():GetPeerVar(IDS))
            return id and obj(id) ~= nil
        end, 120, "the host's squad member here")
        -- The npcx snapshot and the squad row settle within a few frames of the online.
        t.wait(3)
        local values = evaluate(obj(id))
        t.log("peer: " .. encode(values))
        XrrPlayers():SetPeerVar(VALUES, encode(values))
        t.wait(6)
    end,
}

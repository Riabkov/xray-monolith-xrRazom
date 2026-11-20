-- Host + peer: Zaton -> Jupiter with a peer connected. Both functions run once per
-- level (the VM restarts with each load); level.name() tells the entries apart.
-- On Jupiter the host kills a stalker by the peer, which must see a corpse: the
-- peer's mirrors are gated again on the new level.
local READY = "xrr_test_ready"   -- peer -> host: "1" on Zaton
local IDS   = "xrr_test_ids"     -- host -> peer: the Jupiter stalker
local DONE  = "xrr_test_done"    -- peer -> host: ok / fail

local function obj(id) return id and level.object_by_id(id) end

-- Hooked at load, ahead of every CLIENT_READY: host(t) starts only once the peer
-- is counted, and that ready may already have queued its tip. The "joined" tip
-- belongs to the connection's first CLIENT_READY: once on Zaton, never on Jupiter.
local tips = {}
if level.present() and news_manager then
    local orig_tip = news_manager.send_tip
    news_manager.send_tip = function(actor, text, ...)
        tips[#tips + 1] = text
        return orig_tip(actor, text, ...)
    end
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

-- The sweep's host-held count when it armed after the cross-level move's kept cache.
local function host_held_after_transition(t)
    local lines, kept = log_lines(t), nil
    for i = #lines, 1, -1 do
        if lines[i]:find("[PeerMData] load: empty blob", 1, true)
           and lines[i]:find("host-held cache kept", 1, true) then
            kept = i
            break
        end
    end
    if not kept then return nil end
    for i = kept + 1, #lines do
        local held_count = lines[i]:match("%[PeerMData%] sweep armed: %d+ manifest keys, (%d+) host%-held")
        if held_count then return tonumber(held_count) end
    end
end

local function joined_tips(nick)
    local joined, count = string.format(game.translate_string("ui_xrr_join_joined"), nick), 0
    for _, text in ipairs(tips) do
        if text == joined then count = count + 1 end
    end
    return count
end

local function peer_nick_and_avatar()
    local players = XrrPlayers()
    for i = 1, players:GetPeerCount() do
        if not players:IsPeerHostAt(i) then
            return players:GetPeerNicknameAt(i), players:GetPeerLocalIdAt(i)
        end
    end
end

return {
    save         = "test_place",
    timeout      = 600,
    join_timeout = 400,
    reloads      = true,

    host = function(t)
        local players = XrrPlayers()
        local nick, avatar
        t.wait_until(function()
            nick, avatar = peer_nick_and_avatar()
            return nick and nick ~= "" and obj(avatar)
        end, 120, "the peer's avatar")

        if level.name() == "zaton" then
            t.wait_until(function() return players:GetPeerVarOf(nick, READY) == "1" end, 120, "the peer live on Zaton")
            players:SetPeerVarOf(nick, READY, "")
            t.check(joined_tips(nick) == 1, "one joined tip on the first ready", joined_tips(nick) .. " shown")
            local smart = SIMBOARD.smarts_by_names["jup_b1"]
            local se = smart and alife_object(smart.id)
            if not se then t.fail("no jup_b1 smart terrain") end
            t.log("changing level to Jupiter")
            ChangeLevel(se.position, se.m_level_vertex_id, se.m_game_vertex_id, vector():set(0, 0, 0))
            t.wait(1e6)   -- this VM dies with the load
        end

        t.check(level.name() == "jupiter", "host on Jupiter", level.name())
        t.wait_until(function() local object = obj(avatar) return object and object:position():distance_to(db.actor:position()) < 60 end,
                     60, "the peer's avatar near the host")
        t.check(joined_tips(nick) == 0, "no second joined tip after the transition",
                joined_tips(nick) .. " shown")
        local actor = db.actor
        local lvid = level.vertex_in_direction(actor:level_vertex_id(), actor:direction(), 6)
        local se = alife():create("sim_default_stalker_0", level.vertex_position(lvid), lvid, actor:game_vertex_id())
        t.wait_until(function() return se and obj(se.id) end, 30, "the stalker online")
        players:SetPeerVarOf(nick, IDS, tostring(se.id))
        t.wait(6)
        obj(se.id):kill(db.actor)
        t.wait_until(function() return players:GetPeerVarOf(nick, DONE) ~= "" end, 120, "the peer's verdict")
        t.check(players:GetPeerVarOf(nick, DONE) == "ok", "peer saw the Jupiter kill", players:GetPeerVarOf(nick, DONE))
        for _, key in ipairs({ IDS, DONE }) do players:SetPeerVarOf(nick, key, "") end
    end,

    peer = function(t)
        local players = XrrPlayers()
        if level.name() == "zaton" then
            players:SetPeerVar(READY, "1")
            t.wait(1e6)   -- the host changes level; this VM dies with the load
        end

        t.check(level.name() == "jupiter", "peer on Jupiter", level.name())
        -- The move sends no m_data record; the cache the flush left is still the host's.
        local held
        t.wait_until(function() held = host_held_after_transition(t); return held ~= nil end,
                     60, "the m_data sweep to arm on Jupiter")
        t.check(held > 0, "m_data cache kept across the cross-level move", held .. " host-held")
        local id
        t.wait_until(function() id = tonumber(players:GetPeerVar(IDS)); return id ~= nil end, 120, "the host's Jupiter stalker")
        t.wait_until(function() return obj(id) ~= nil end, 60, "the stalker mirror")
        t.wait_until(function() local object = obj(id) return object and not object:alive() end, 30, "the host's kill")
        t.check(true, "mirror died with the host's kill on the new level")
        players:SetPeerVar(DONE, "ok")
        t.wait(3)
    end,
}

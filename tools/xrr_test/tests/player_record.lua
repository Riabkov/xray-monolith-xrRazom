-- Host + peer: a stash the peer empties credits the peer, not the host; the peer's
-- own PeerVar store refuses a key past the host's count cap; NearestPlayerInRangeXZ
-- finds the peer's avatar alive and drops it once the peer dies.
local STASH = "xrr_test_stash"     -- host -> peer: the treasure id to report cleaned
local DONE  = "xrr_test_peer_ok"   -- peer -> host: "1" once its checks ran
local DIE   = "xrr_test_die"       -- host -> peer: "1" = kill yourself now
local FAKE_TREASURE = 65000        -- no object; xrr_on_stash_cleaned only reads the caches table
local CAP_KEYS = 40                -- past XRR_PEER_VAR_COUNT_MAX (32)

local function obj(id) return id and level.object_by_id(id) end

local function stashes_found()
    local statistic = game_statistics.actor_statistics["stashes_found"]
    return statistic and statistic.count or 0
end

-- The roster calls are 1-based.
local function peer_of_roster()
    local players = XrrPlayers()
    for i = 1, players:GetPeerCount() do
        if not players:IsPeerHostAt(i) then
            return players:GetPeerNicknameAt(i), players:GetPeerLocalIdAt(i), players:GetPeerNetidAt(i)
        end
    end
end

return {
    save    = "29",
    timeout = 360,

    host = function(t)
        local players = XrrPlayers()
        local nick, avatar, netid
        t.wait_until(function()
            nick, avatar, netid = peer_of_roster()
            return nick and nick ~= "" and obj(avatar)
        end, 90, "the peer's avatar")
        netid = tostring(netid)

        local pos = obj(avatar):position()
        local near = players:NearestPlayerInRangeXZ(pos.x, pos.z, 0.5)
        t.check(near == netid, "living avatar is the nearest player", "got '" .. near .. "', want " .. netid)

        local host_before = stashes_found()
        treasure_manager.caches[FAKE_TREASURE] = true
        players:SetPeerVarOf(nick, STASH, tostring(FAKE_TREASURE))
        t.wait_until(function() return players:GetPeerVarOf(nick, DONE) == "1" end, 90, "the peer's checks")
        t.check(stashes_found() == host_before, "host not credited with the peer's stash",
                string.format("before=%d after=%d", host_before, stashes_found()))
        t.check(treasure_manager.caches[FAKE_TREASURE] == nil, "treasure entry cleared")
        treasure_manager.caches[FAKE_TREASURE] = nil
        players:SetPeerVarOf(nick, STASH, "")
        players:SetPeerVarOf(nick, DONE, "")

        players:SetPeerVarOf(nick, DIE, "1")
        t.wait_until(function()
            local av = obj(avatar)
            return av and not av:alive()
        end, 60, "the peer's avatar to die")
        pos = obj(avatar):position()
        near = players:NearestPlayerInRangeXZ(pos.x, pos.z, 0.5)
        t.check(near ~= netid, "dead avatar is not counted", "got '" .. near .. "'")
        players:SetPeerVarOf(nick, DIE, "")
    end,

    peer = function(t)
        local players = XrrPlayers()
        local id
        t.wait_until(function()
            id = tonumber(players:GetPeerVar(STASH))
            return id ~= nil
        end, 90, "the host's treasure id")

        local before = stashes_found()
        XrrWorld():SendPeerStashCleaned(id)
        t.wait_until(function() return stashes_found() == before + 1 end, 30, "the stash credit")
        t.check(stashes_found() == before + 1, "peer credited with its stash")

        for i = 1, CAP_KEYS do players:SetPeerVar("xrr_t_cap_" .. i, "x") end
        local kept = 0
        for i = 1, CAP_KEYS do
            if players:GetPeerVar("xrr_t_cap_" .. i) ~= "" then kept = kept + 1 end
        end
        t.check(players:GetPeerVar("xrr_t_cap_" .. CAP_KEYS) == "", "key past the cap refused locally",
                "kept " .. kept .. " of " .. CAP_KEYS)
        t.check(kept > 0 and kept < CAP_KEYS, "keys under the cap kept", "kept " .. kept)
        for i = 1, CAP_KEYS do players:SetPeerVar("xrr_t_cap_" .. i, "") end

        players:SetPeerVar(DONE, "1")
        t.wait_until(function() return players:GetPeerVar(DIE) == "1" end, 90, "the host's go to die")
        -- Last, and no wait after it: a dead actor gets no actor_on_update, so the role
        -- must end in this tick to log DONE and quit.
        db.actor:kill(db.actor)
    end,
}

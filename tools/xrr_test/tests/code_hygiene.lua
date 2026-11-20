-- Host + peer: the paths the code-hygiene refactors touched.
--   avatar  each side's avatar is registered at one id, as section xrr_avatar
--   rank    a peer rank gain reaches its own SE and the host's avatar
--           (vanilla SetRank writes the CSE; xrRazom no longer does it a second time)
--   stash   a stash spot the host marks on a shared box reaches the peer (recv_stash_add)
local GO_RANK   = "xrr_t_go_rank"     -- host -> peer: "1" = change rank now
local RANK_DONE = "xrr_t_rank_done"   -- peer -> host: the peer's new rank
local STASH     = "xrr_t_stash"       -- host -> peer: the marked box id
local STASH_OK  = "xrr_t_stash_ok"    -- peer -> host: "ok" / "fail"
local RANK_GAIN = 37
local SPOT      = "treasure"

local function avatar_slot(want_host)
    local players = XrrPlayers()
    for i = 1, players:GetPeerCount() do
        if players:IsPeerHostAt(i) == want_host then
            return players:GetPeerNicknameAt(i), players:GetPeerLocalIdAt(i)
        end
    end
end

local function check_avatar(t, id, who)
    local se = id and alife_object(id)
    t.check(se ~= nil, who .. " avatar has a server entity", tostring(id))
    t.check(XrrPlayers():IsPlayerDummy(id), who .. " avatar is a registered dummy", tostring(id))
    t.check(se and se:section_name() == "xrr_avatar", who .. " avatar section",
            se and se:section_name() or "nil")
end

-- A treasure box both worlds hold (non-creatures ride the save) and nothing marks yet.
local function unmarked_stash_box()
    for id in pairs(treasure_manager.caches or {}) do
        local se = alife_object(id)
        if se and level.map_has_object_spot(id, SPOT) == 0 then return id end
    end
end

return {
    save    = "29",
    timeout = 300,

    host = function(t)
        local players = XrrPlayers()
        local nick, avatar
        t.wait_until(function()
            nick, avatar = avatar_slot(false)
            return nick and nick ~= "" and avatar and avatar ~= 0 and level.object_by_id(avatar)
        end, 90, "the peer's avatar")
        local function say(key, value) players:SetPeerVarOf(nick, key, value) end
        local function hear(key) return players:GetPeerVarOf(nick, key) end

        check_avatar(t, avatar, "peer's")

        -- rank
        say(GO_RANK, "1")
        t.wait_until(function() return hear(RANK_DONE) ~= "" end, 60, "the peer's rank change")
        local want = tonumber(hear(RANK_DONE))
        local av = level.object_by_id(avatar)
        t.wait_until(function() return av:character_rank() == want end, 20, "the avatar's rank")
        -- The avatar's CSE reaches Lua as a plain cse_abstract (no rank()); SetRank writes
        -- it in the same call that sets this.
        t.check(av:character_rank() == want, "avatar rank follows the peer",
                string.format("avatar=%d peer=%s", av:character_rank(), tostring(want)))

        -- stash
        local box = unmarked_stash_box()
        if not box then t.fail("no unmarked treasure box in this save") end
        level.map_add_object_spot_ser(box, SPOT, "xrr_test stash")
        say(STASH, tostring(box))
        t.wait_until(function() return hear(STASH_OK) ~= "" end, 60, "the peer's stash verdict")
        t.check(hear(STASH_OK) == "ok", "stash spot reached the peer", hear(STASH_OK))
        level.map_remove_object_spot(box, SPOT)

        for _, key in ipairs({ GO_RANK, RANK_DONE, STASH, STASH_OK }) do say(key, "") end
        t.wait(2)
    end,

    peer = function(t)
        local players = XrrPlayers()
        local function hear(key) return players:GetPeerVar(key) end

        local _, host_avatar
        t.wait_until(function()
            _, host_avatar = avatar_slot(true)
            return host_avatar and host_avatar ~= 0 and level.object_by_id(host_avatar)
        end, 60, "the host's avatar")
        check_avatar(t, host_avatar, "host's")

        -- rank
        t.wait_until(function() return hear(GO_RANK) == "1" end, 90, "the host's go for rank")
        local before = db.actor:character_rank()
        db.actor:change_character_rank(RANK_GAIN)
        local now = db.actor:character_rank()
        t.check(now == before + RANK_GAIN, "peer rank changed",
                string.format("before=%d now=%d", before, now))
        local se = alife():actor()
        t.check(se and se:rank() == now, "peer SE rank matches its actor",
                string.format("se=%s actor=%d", se and tostring(se:rank()) or "nil", now))
        players:SetPeerVar(RANK_DONE, tostring(now))

        -- stash
        t.wait_until(function() return tonumber(hear(STASH)) ~= nil end, 90, "the host's stash id")
        local box = tonumber(hear(STASH))
        local deadline = time_global() + 20000
        while level.map_has_object_spot(box, SPOT) == 0 and time_global() < deadline do t.wait(0.5) end
        local got = level.map_has_object_spot(box, SPOT) ~= 0
        t.check(got, "stash spot on the peer's map", "box " .. box)
        players:SetPeerVar(STASH_OK, got and "ok" or "fail")
        t.wait(3)
    end,
}

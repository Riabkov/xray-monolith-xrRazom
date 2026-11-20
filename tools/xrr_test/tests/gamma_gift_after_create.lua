-- GAMMA host + peer (-Gamma -Peer): a host-as-giver gift sent the moment the item
-- exists. The peer's copy is then still spawning when ITEM_MOVE and GIVE arrive, so
-- the gift must link that copy rather than claim its id and spawn a second one.
local MEAT = "meat_dog"

local function peer_slot()
    local players = XrrPlayers()
    for i = 1, players:GetPeerCount() do
        if not players:IsPeerHostAt(i) then return players:GetPeerNicknameAt(i), players:GetPeerNetidAt(i) end
    end
end

local function held_by_actor(id)
    local object = level.object_by_id(id)
    local parent = object and object:parent()
    return parent ~= nil and parent:id() == db.actor:id()
end

return {
    save    = "test_place",
    timeout = 240,

    host = function(t)
        local players = XrrPlayers()
        local nick, netid
        t.wait_until(function() nick, netid = peer_slot(); return nick and nick ~= "" end, 90, "the peer")
        local function say(key, value) players:SetPeerVarOf(nick, key, value) end
        local function hear(key) return players:GetPeerVarOf(nick, key) end
        t.wait_until(function() return hear("live") == "1" end, 120, "the peer live")

        local se = alife_create_item(MEAT, db.actor)
        if not se then t.fail(MEAT .. " not created") end
        local id = se.id
        t.wait_until(function() return held_by_actor(id) end, 10, "the meat in the host's inventory")
        players:SendGiveItem(netid, id)
        say("gift", tostring(id))
        t.wait_until(function() return hear("gift_ok") ~= "" end, 60, "the peer's verdict")
        t.check(hear("gift_ok") == "ok", "the gift reached the peer's inventory", hear("gift_ok"))
        for _, key in ipairs({ "live", "gift", "gift_ok" }) do say(key, "") end
    end,

    peer = function(t)
        local players = XrrPlayers()
        players:SetPeerVar("live", "1")
        t.wait_until(function() return players:GetPeerVar("gift") ~= "" end, 90, "the host's gift")
        local id = tonumber(players:GetPeerVar("gift"))
        local limit = time_global() + 20000
        t.wait_until(function() return held_by_actor(id) or time_global() > limit end, 30, "the gift")
        local object = level.object_by_id(id)
        local se = alife_object(id)
        local ok = held_by_actor(id) and object:section() == MEAT and se and se.parent_id == db.actor:id()
        t.check(ok, "the gift is in our inventory, client and server agreeing",
                tostring(object and object:parent() and object:parent():id()) .. " / " .. tostring(se and se.parent_id))
        players:SetPeerVar("gift_ok", ok and "ok" or "fail")
        t.wait(3)
    end,
}

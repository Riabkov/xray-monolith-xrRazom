-- Host + peer: the possession seams between a peer's inventory and its avatar.
--   gift    a host-as-giver gift moves into the avatar and lands in the peer's inventory
--   drop    the peer drops it; the host's copy goes to the ground at the same id
--   remove  a peer-minted item reaches the avatar (ADD) and leaves it on release (REMOVE)
--   race    a peer DROP landing after the host destroyed that id does not re-create it
-- The race needs both orders forced: the peer's fake lag (each way) makes its drop reach
-- the peer before the host's REMOVE does, and reach the host after the host's release.
local LAG_MS = 1500

local function peer_slot()
    local players = XrrPlayers()
    for i = 1, players:GetPeerCount() do
        if not players:IsPeerHostAt(i) then
            return players:GetPeerNicknameAt(i), players:GetPeerNetidAt(i), players:GetPeerLocalIdAt(i)
        end
    end
end

local function parent_of(id)
    local se = id and alife_object(id)
    return se and se.parent_id
end

local function section_of(id)
    local se = id and alife_object(id)
    return se and se:section_name()
end

local function held_by_actor(id)
    local object = level.object_by_id(id)
    local parent = object and object:parent()
    return parent ~= nil and parent:id() == db.actor:id()
end

-- A peer's Lua create is blocked outside the chain window; inside it mints from the lease.
local function peer_mint(section)
    XrrNet():SetPeerChainWindow(true)
    local ok, se = pcall(alife_create_item, section, db.actor)
    XrrNet():SetPeerChainWindow(false)
    return ok and se and se.id
end

return {
    save    = "29",
    timeout = 420,

    host = function(t)
        local players = XrrPlayers()
        local nick, netid, avatar
        t.wait_until(function()
            nick, netid, avatar = peer_slot()
            return nick and nick ~= "" and avatar and avatar ~= 0
        end, 90, "the peer's avatar")
        local function say(key, value) players:SetPeerVarOf(nick, key, value) end
        local function hear(key) return players:GetPeerVarOf(nick, key) end
        t.defer(function()
            for _, key in ipairs({ "gift", "gift_ok", "minted", "release", "raced", "lag", "lagged",
                                   "drop", "unlag", "race_ok" }) do
                say(key, "")
            end
        end)

        -- gift
        local se = alife_create_item("bandage", db.actor)
        if not se then t.fail("bandage not created") end
        local gift = se.id
        t.wait_until(function() return held_by_actor(gift) end, 10, "the bandage in the host's inventory")
        players:SendGiveItem(netid, gift)
        t.wait_until(function() return parent_of(gift) == avatar end, 10, "the gift in the avatar")
        t.check(parent_of(gift) == avatar, "gift moved into the peer's avatar")
        say("gift", tostring(gift))
        t.wait_until(function() return hear("gift_ok") ~= "" end, 30, "the peer's gift verdict")
        t.check(hear("gift_ok") == "ok", "gift reached the peer's inventory", hear("gift_ok"))

        -- drop
        t.wait_until(function() return parent_of(gift) == 65535 end, 30, "the dropped gift on the ground")
        t.check(section_of(gift) == "bandage", "drop kept the same id and section", tostring(section_of(gift)))

        -- remove
        t.wait_until(function() return hear("minted") ~= "" end, 30, "the peer's minted medkit")
        local minted = tonumber(hear("minted"))
        t.wait_until(function() return parent_of(minted) == avatar end, 15, "ADD into the avatar")
        t.check(section_of(minted) == "medkit", "ADD put the peer's medkit in the avatar", tostring(section_of(minted)))
        say("release", "1")
        t.wait_until(function() return alife_object(minted) == nil end, 15, "REMOVE releasing the avatar's copy")
        t.check(alife_object(minted) == nil, "REMOVE released the avatar's copy")

        -- race
        t.wait_until(function() return hear("raced") ~= "" end, 30, "the peer's race medkit")
        local raced = tonumber(hear("raced"))
        t.wait_until(function() return parent_of(raced) == avatar end, 15, "the race medkit in the avatar")
        say("lag", "1")
        t.wait_until(function() return hear("lagged") == "1" end, 30, "the peer's lag")
        say("drop", "1")
        t.wait(LAG_MS / 1000)          -- the peer has dropped; its DROP is still on the wire
        t.check(parent_of(raced) == avatar, "race medkit still in the avatar at release time",
                tostring(parent_of(raced)))
        alife_release_id(raced)
        t.wait((LAG_MS * 3) / 1000)    -- the DROP lands and is judged
        t.check(alife_object(raced) == nil, "a DROP after the host's destroy did not re-create the item",
                tostring(section_of(raced)) .. " parent " .. tostring(parent_of(raced)))
        say("unlag", "1")
        t.wait_until(function() return hear("race_ok") ~= "" end, 30, "the peer's race verdict")
        t.check(hear("race_ok") == "ok", "race medkit gone on the peer", hear("race_ok"))
    end,

    peer = function(t)
        local players = XrrPlayers()
        local function hear(key) return players:GetPeerVar(key) end
        t.defer(function() t.cmd("xrr_net_sim off") end)

        -- gift, then drop it
        t.wait_until(function() return hear("gift") ~= "" end, 90, "the host's gift")
        local gift = tonumber(hear("gift"))
        t.wait_until(function() return held_by_actor(gift) end, 20, "the gift in our inventory")
        local object = level.object_by_id(gift)
        local ok = held_by_actor(gift) and object:section() == "bandage"
        t.check(ok, "gift in the peer's inventory")
        players:SetPeerVar("gift_ok", ok and "ok" or "fail")
        if not ok then t.fail("no gift to drop") end
        db.actor:drop_item(object)
        t.wait_until(function() return not held_by_actor(gift) end, 10, "the gift dropped")

        -- remove
        local minted = peer_mint("medkit")
        if not minted then t.fail("medkit mint refused on the peer") end
        t.wait_until(function() return held_by_actor(minted) end, 10, "the minted medkit in our inventory")
        players:SetPeerVar("minted", tostring(minted))
        t.wait_until(function() return hear("release") == "1" end, 30, "the host's go to release")
        alife_release_id(minted)
        t.wait_until(function() return level.object_by_id(minted) == nil end, 10, "our medkit released")

        -- race
        local raced = peer_mint("medkit")
        if not raced then t.fail("race medkit mint refused on the peer") end
        t.wait_until(function() return held_by_actor(raced) end, 10, "the race medkit in our inventory")
        players:SetPeerVar("raced", tostring(raced))
        t.wait_until(function() return hear("lag") == "1" end, 30, "the host's go to lag")
        t.cmd("xrr_net_sim " .. LAG_MS)
        players:SetPeerVar("lagged", "1")
        t.wait_until(function() return hear("drop") == "1" end, 30, "the host's go to drop")
        local raced_object = level.object_by_id(raced)
        t.check(raced_object ~= nil and held_by_actor(raced), "race medkit still ours when the drop goes out")
        if raced_object then db.actor:drop_item(raced_object) end
        t.wait_until(function() return hear("unlag") == "1" end, 60, "the host's verdict")
        t.cmd("xrr_net_sim off")
        t.wait_until(function() return level.object_by_id(raced) == nil and alife_object(raced) == nil end,
                     15, "the race medkit gone here")
        local gone = level.object_by_id(raced) == nil and alife_object(raced) == nil
        t.check(gone, "race medkit gone on the peer")
        players:SetPeerVar("race_ok", gone and "ok" or "fail")
        t.wait(3)
    end,
}

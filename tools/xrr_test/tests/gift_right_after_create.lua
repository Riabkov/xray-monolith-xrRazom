-- Host + peer: a host-as-giver gift sent before the item's creation fact has drained.
-- The give runs from actor_on_item_take, inside the client spawn's ownership event, which
-- CLevel::OnFrame processes ahead of the object update whose xrr_tick drains the fact.
-- With spawn_antifreeze 0 that spawn is the first one after the create, so the give is in
-- the creating frame or the next: before the first drain that may apply the fact.
local GIFT    = "xrr_t_gift_now"      -- host -> peer: the gift's id
local GIFT_OK = "xrr_t_gift_now_ok"   -- peer -> host: "ok" or "fail"
-- peer -> host: its test body runs. A peer still behind its join holds the gift's facts
-- and drops seconds later, which hides the lost spawn.
local STARTED = "xrr_t_gift_now_started"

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

local function held_by_actor(id)
    local object = level.object_by_id(id)
    local parent = object and object:parent()
    return parent ~= nil and parent:id() == db.actor:id()
end

return {
    save    = "29",
    timeout = 180,

    host = function(t)
        local players = XrrPlayers()
        local nick, netid, avatar
        t.wait_until(function()
            nick, netid, avatar = peer_slot()
            return nick and nick ~= "" and avatar and avatar ~= 0
        end, 90, "the peer's avatar")
        t.wait_until(function() return players:GetPeerVarOf(nick, STARTED) == "1" end, 90, "the peer's test start")

        local gift_id, give_frame
        local function give_on_take(item)
            if gift_id == nil or item:id() ~= gift_id or give_frame then return end
            give_frame = device().frame
            players:SendGiveItem(netid, gift_id)
        end
        local antifreeze = get_console():get_integer("spawn_antifreeze")
        t.defer(function()
            UnregisterScriptCallback("actor_on_item_take", give_on_take)
            t.cmd("spawn_antifreeze " .. antifreeze)
            for _, key in ipairs({ GIFT, GIFT_OK, STARTED }) do players:SetPeerVarOf(nick, key, "") end
        end)
        t.cmd("spawn_antifreeze 0")
        RegisterScriptCallback("actor_on_item_take", give_on_take)

        local se = alife_create_item("bandage", db.actor)
        if not se then t.fail("bandage not created") end
        gift_id = se.id
        local create_frame = device().frame
        t.wait_until(function() return give_frame ~= nil end, 10, "the give from the take callback")
        t.check(give_frame <= create_frame + 1, "the give ran before the creation fact could drain (create " .. create_frame .. ", give " .. give_frame .. ")",
                "created in frame " .. create_frame .. ", given in frame " .. give_frame)
        t.wait_until(function() return parent_of(gift_id) == avatar end, 10, "the gift in the avatar")
        players:SetPeerVarOf(nick, GIFT, tostring(gift_id))

        t.wait_until(function() return players:GetPeerVarOf(nick, GIFT_OK) ~= "" end, 30, "the peer's gift verdict")
        t.check(players:GetPeerVarOf(nick, GIFT_OK) == "ok", "the gift reached the peer's inventory",
                players:GetPeerVarOf(nick, GIFT_OK))
        t.wait_until(function() return parent_of(gift_id) == 65535 end, 30, "the dropped gift on the ground")
        local landed = alife_object(gift_id)
        t.check(landed and landed:section_name() == "bandage", "the drop kept the same id and section",
                tostring(landed and landed:section_name()))
    end,

    peer = function(t)
        local players = XrrPlayers()
        players:SetPeerVar(STARTED, "1")
        t.wait_until(function() return players:GetPeerVar(GIFT) ~= "" end, 90, "the host's gift")
        local gift_id = tonumber(players:GetPeerVar(GIFT))
        t.wait_until(function() return held_by_actor(gift_id) end, 20, "the gift in our inventory")
        local object = level.object_by_id(gift_id)
        local ok = object:section() == "bandage"
        t.check(ok, "the gift is a bandage", object:section())
        players:SetPeerVar(GIFT_OK, ok and "ok" or "fail")
        if not ok then t.fail("no gift to drop") end
        db.actor:drop_item(object)
        t.wait_until(function() return not held_by_actor(gift_id) end, 10, "the gift dropped")
        t.wait(3)
    end,
}

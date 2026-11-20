-- Host + peer: the avatar's active weapon follows the peer's slot switches
-- (PLAYER_STATE's slot through reconcile_drawn_weapon). The peer draws each weapon
-- slot it has filled in turn; the host checks the avatar holds the same item id.
-- A holster ends it: the sender then reports the slung weapon, so it is only logged.
local DRAWN = "xrr_t_drawn"   -- peer -> host: "<round>:<slot>:<item id>" just activated
local SEEN  = "xrr_t_seen"    -- host -> peer: the key it saw on the avatar
local DONE  = "xrr_t_done"    -- peer -> host: "1" once every slot was tried

local function peer_slot()
    local players = XrrPlayers()
    for i = 1, players:GetPeerCount() do
        if not players:IsPeerHostAt(i) then return players:GetPeerNicknameAt(i), players:GetPeerLocalIdAt(i) end
    end
end

local function weapon_slots()
    local out = {}
    for _, slot in ipairs({ 1, 2, 3 }) do
        local it = db.actor:item_in_slot(slot)
        if it and it:is_weapon() then out[#out + 1] = { slot = slot, id = it:id() } end
    end
    return out
end

return {
    save    = "29",
    timeout = 300,

    host = function(t)
        local players = XrrPlayers()
        local nick, avatar
        t.wait_until(function()
            nick, avatar = peer_slot()
            return nick and nick ~= "" and avatar and level.object_by_id(avatar)
        end, 90, "the peer's avatar")
        local av = level.object_by_id(avatar)
        local seen = {}
        local deadline = time_global() + 240000
        while players:GetPeerVarOf(nick, DONE) ~= "1" and time_global() < deadline do
            local drawn = players:GetPeerVarOf(nick, DRAWN)
            if drawn ~= "" and not seen[drawn] then
                local _, slot, id = drawn:match("^(%d+):(%d+):(%d+)$")
                slot, id = tonumber(slot), tonumber(id)
                local ok = false
                local limit = time_global() + 10000
                while time_global() < limit do
                    local active_item = av:active_item()
                    if av:active_slot() == slot and active_item and active_item:id() == id then ok = true break end
                    t.wait(0.25)
                end
                local active_item = av:active_item()
                t.check(ok, "avatar draws slot " .. slot,
                        string.format("want %d:%d, avatar %d:%s", slot, id, av:active_slot(),
                                      active_item and tostring(active_item:id()) or "none"))
                seen[drawn] = true
                players:SetPeerVarOf(nick, SEEN, drawn)
            end
            t.wait(0.25)
        end
        t.check(players:GetPeerVarOf(nick, DONE) == "1", "peer finished its slot walk")
        local active_item = av:active_item()
        t.log(string.format("after holster: avatar slot %d item %s", av:active_slot(),
                            active_item and active_item:section() or "none"))
        for _, key in ipairs({ DRAWN, SEEN, DONE }) do players:SetPeerVarOf(nick, key, "") end
    end,

    peer = function(t)
        local players = XrrPlayers()
        local slots = weapon_slots()
        t.check(#slots >= 2, "peer has two weapon slots to switch", tostring(#slots))
        if #slots == 0 then t.fail("no weapon in slots 1-3") end
        -- Twice round, so a switch back to an earlier slot is covered too.
        for round = 1, 2 do
            for _, entry in ipairs(slots) do
                db.actor:activate_slot(entry.slot)
                t.wait_until(function()
                    local active_item = db.actor:active_item()
                    return db.actor:active_slot() == entry.slot and active_item and active_item:id() == entry.id
                end, 10, "slot " .. entry.slot .. " drawn here")
                local key = round .. ":" .. entry.slot .. ":" .. entry.id
                players:SetPeerVar(DRAWN, key)
                t.wait_until(function() return players:GetPeerVar(SEEN) == key end, 20,
                             "the host to see slot " .. entry.slot)
                t.wait(1)
            end
        end
        db.actor:activate_slot(0)
        t.wait(3)
        players:SetPeerVar(DONE, "1")
        t.wait(3)
    end,
}

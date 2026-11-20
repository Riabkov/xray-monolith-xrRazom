-- Host + peer: a peer's DESPAWN_REQUEST is judged and carried out in C++. The peer packs
-- up a host-deployed sleeping bag through the real item_tent path; the host must drop
-- the bed, its spot and item_tent's tracking. Requests naming the actor, a creature or
-- its squad must leave them alive.
local BED     = "xrr_test_bed"       -- host -> peer: id of the bed beside the peer
local REFUSED = "xrr_test_refused"   -- peer -> host: "<npc>,<squad>" it asked to release
local PACKED  = "xrr_test_packed"    -- peer -> host: "ok" or "fail"
local SPOT    = "ui_pda2_actor_sleep_location"

local function peer_nick_and_avatar()
    local players = XrrPlayers()
    for i = 1, players:GetPeerCount() do
        if not players:IsPeerHostAt(i) then return players:GetPeerNicknameAt(i), players:GetPeerLocalIdAt(i) end
    end
end

local function nearest_creature()
    local found
    level.iterate_nearest(db.actor:position(), 300, function(object)
        if object and object:id() ~= 0 and (IsStalker(object) or IsMonster(object)) and object:alive()
           and not XrrPlayers():IsPlayerDummy(object:id()) then
            local se = alife_object(object:id())
            if se and se.group_id and se.group_id ~= 65535 and alife_object(se.group_id) then
                found = se
                return true
            end
        end
        return false
    end)
    return found
end

return {
    save    = "29",
    timeout = 360,

    host = function(t)
        local players = XrrPlayers()
        local nick, avatar
        t.wait_until(function()
            nick, avatar = peer_nick_and_avatar()
            return nick and nick ~= "" and avatar and avatar ~= 0 and level.object_by_id(avatar)
        end, 90, "the peer's avatar")

        local av = level.object_by_id(avatar)
        local se = alife_create("ph_sleepbag", av:position(), av:level_vertex_id(), av:game_vertex_id())
        if not se then t.fail("ph_sleepbag not created") end
        local bed = se.id
        level.map_add_object_spot_ser(bed, SPOT, "xrr test bed")
        item_tent.get_spawned_sleepbags()[bed] = true
        t.log("deployed bed " .. bed)
        players:SetPeerVarOf(nick, BED, tostring(bed))

        t.wait_until(function() return alife_object(bed) == nil end, 90, "the host releases the bed")
        t.check(alife_object(bed) == nil, "bed released on the host")
        t.check(level.map_has_object_spot(bed, SPOT) == 0, "bed spot removed on the host")
        t.check(item_tent.get_spawned_sleepbags()[bed] == nil, "bed dropped from item_tent's tracking")

        t.wait_until(function() return players:GetPeerVarOf(nick, PACKED) ~= "" end, 60, "the peer's pack-up verdict")
        t.check(players:GetPeerVarOf(nick, PACKED) == "ok", "pack-up complete on the peer")

        t.wait_until(function() return players:GetPeerVarOf(nick, REFUSED) ~= "" end, 60, "the peer's refused ids")
        t.wait(3)
        t.check(alife_object(0) ~= nil, "actor survives a request for id 0")
        local npc, squad = players:GetPeerVarOf(nick, REFUSED):match("^(%d+),(%d+)$")
        if npc then
            t.check(alife_object(tonumber(npc)) ~= nil, "creature survives a request", npc)
            t.check(alife_object(tonumber(squad)) ~= nil, "squad survives a request", squad)
        else
            t.log("no creature near the peer: creature and squad refusals not exercised")
        end

        for _, key in ipairs({ BED, REFUSED, PACKED }) do players:SetPeerVarOf(nick, key, "") end
    end,

    peer = function(t)
        local players = XrrPlayers()
        t.wait_until(function() return players:GetPeerVar(BED) ~= "" end, 90, "the host's bed")
        local bed = tonumber(players:GetPeerVar(BED))
        t.wait_until(function()
            local host_id = XrrAlife():StashHostId(bed)
            return level.object_by_id(bed) ~= nil and host_id and host_id ~= 0
        end, 30, "the bed online and linked here")

        alife_create_item("compression_bag", db.actor)
        local bag
        t.wait_until(function() bag = db.actor:object("compression_bag"); return bag ~= nil end,
                     15, "a compression bag in the inventory")
        item_tent.use_compression_bag(bag, 5)

        t.wait_until(function()
            return alife_object(bed) == nil and level.map_has_object_spot(bed, SPOT) == 0
        end, 30, "the bed and its spot gone here")
        local packed = alife_object(bed) == nil and level.map_has_object_spot(bed, SPOT) == 0
        t.check(packed, "bed and spot gone on the peer")
        t.wait_until(function() return db.actor:object("itm_sleepbag") ~= nil end, 15, "the sleeping bag returned")
        t.check(db.actor:object("compression_bag") == nil, "compression bag consumed")
        players:SetPeerVar(PACKED, packed and "ok" or "fail")

        XrrAlife():RequestEntityDespawn(0)
        local se = nearest_creature()
        if se then
            XrrAlife():RequestEntityDespawn(se.id)
            XrrAlife():RequestEntityDespawn(se.group_id)
            t.log("asked to release creature " .. se.id .. " and squad " .. se.group_id)
            players:SetPeerVar(REFUSED, se.id .. "," .. se.group_id)
        else
            players:SetPeerVar(REFUSED, "none")
        end
        t.wait(5)
        t.check(db.actor ~= nil and db.actor:alive(), "the peer's actor unaffected")
    end,
}

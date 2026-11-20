-- Host + peer: lighting a campfire with a match runs vanilla bind_campfire on every machine.
-- Each side calls campfire_go_on(<match>) with no campfire, the call Animated Campfire Ignition
-- makes: the match is used up, and a peer's lit fire reaches the host by the campfire's id.
local GO  = "xrr_t_cfm_go"    -- host -> peer: the campfire id
local ACK = "xrr_t_cfm_ack"   -- peer -> host: "ok" or what failed
local TRIES = 8               -- rain_pass can fail a strike; each try costs one match

local function guest()
    local players = XrrPlayers()
    for i = 1, players:GetPeerCount() do
        if not players:IsPeerHostAt(i) then return players:GetPeerNicknameAt(i), players:GetPeerNetidAt(i) end
    end
end

local function match_count()
    local count = 0
    db.actor:iterate_inventory(function(_, item)
        if item:section() == "matches" then count = count + 1 end
    end, db.actor)
    return count
end

local function campfire(id)
    local obj = level.object_by_id(id)
    return obj and obj:get_campfire()
end

-- Within bind_campfire's 2 m² reach of the fire. The actor can settle short of the spot
-- set (a peer landed at 3 m²), so step in until vanilla's own lookup finds this fire.
local function stand_at(t, id)
    local pos = level.object_by_id(id):position()
    for _, off in ipairs({ 1, 0.7, 0.4 }) do
        db.actor:set_actor_position(vector():set(pos.x + off, pos.y, pos.z))
        t.wait(1)
        local near = bind_campfire.get_nearby_campfire(2, false)
        if near and near:id() == id then return end
    end
    t.fail(string.format("not within reach of campfire %d: dist2 %.2f", id,
           db.actor:position():distance_to_sqr(pos)))
end

-- Strikes until the fire is lit; true when every strike used up exactly one match.
local function light(t, id)
    local each_used = true
    for _ = 1, TRIES do
        local before = match_count()
        local match_item = db.actor:object("matches")
        if not match_item then break end
        local mid = match_item:id()
        bind_campfire.campfire_go_on(match_item)
        local deadline = time_global() + 10000
        while match_count() == before and time_global() < deadline do t.wait(0.2) end
        t.log(string.format("strike match %d: %d -> %d, object %s, lit %s", mid, before, match_count(),
              level.object_by_id(mid) and "kept" or "gone", tostring(campfire(id):is_on())))
        each_used = each_used and match_count() == before - 1
        if campfire(id):is_on() then break end
    end
    return campfire(id):is_on(), each_used
end

return {
    save    = "29",
    timeout = 300,

    host = function(t)
        local players = XrrPlayers()
        local nick, netid
        t.wait_until(function()
            nick, netid = guest()
            return nick and nick ~= ""
        end, 90, "the peer")

        local id
        for cid, binder in pairs(bind_campfire.campfires_all) do
            if binder.campfire and level.object_by_id(cid) then id = cid break end
        end
        if not id then return t.fail("no online campfire on this level") end
        t.log("campfire " .. id .. ", rain " .. tostring(level.rain_factor()))

        if campfire(id):is_on() then campfire(id):turn_off() end
        for _ = 1, TRIES do alife_create_item("matches", db.actor) end
        t.wait_until(function() return match_count() >= TRIES end, 15, "the host's matches")
        stand_at(t, id)
        local lit, used = light(t, id)
        t.check(lit, "host lit the campfire with a match")
        t.check(used, "each host strike used up one match")

        campfire(id):turn_off()
        for _ = 1, TRIES do players:SendGiftSection(netid, "matches", 1) end
        players:SetPeerVarOf(nick, GO, tostring(id))
        local ack
        t.wait_until(function()
            ack = players:GetPeerVarOf(nick, ACK)
            return ack ~= ""
        end, 120, "the peer's strike")
        t.check(ack == "ok", "peer lit its campfire with a match", ack)
        t.wait_until(function() return campfire(id):is_on() end, 10, "the peer's flame on the host")
        t.check(campfire(id):is_on(), "the peer's lit campfire reached the host")

        campfire(id):turn_off()
        t.peers_done()
        players:SetPeerVarOf(nick, GO, "")
        players:SetPeerVarOf(nick, ACK, "")
    end,

    peer = function(t)
        local players = XrrPlayers()
        local id
        t.wait_until(function()
            id = tonumber(players:GetPeerVar(GO))
            return id ~= nil
        end, 120, "the host's campfire")
        t.wait_until(function() return match_count() >= TRIES end, 30, "the gifted matches")
        t.wait_until(function() return campfire(id) and not campfire(id):is_on() end, 15, "the fire out here")
        stand_at(t, id)
        local lit, used = light(t, id)
        t.check(used, "each peer strike used up one match")
        players:SetPeerVar(ACK, lit and used and "ok" or ("lit=" .. tostring(lit) .. " used=" .. tostring(used)))
        t.wait(3)
        players:SetPeerVar(ACK, "")
    end,
}

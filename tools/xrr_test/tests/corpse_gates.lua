-- Host + peer: a mirror's corpse is still the host's.
-- Run with -Peer. The host spawns two stalkers next to the peer, marks one as a
-- companion and kills both. On the peer, the dead companion leaves the roster, the
-- host's npcx_ info reaches the corpse, a local npcx_ write or invulnerable flag on
-- the corpse is refused, and the mirror holds the host's bolt alive and the host's
-- items dead.
local VAR = "xrr_test_ids"     -- host -> peer: "a,b"
local DONE = "xrr_test_peer"   -- peer -> host: "listed", then "done"
local INV = "xrr_test_inv"     -- host -> peer: the sorted item sections of the host's corpse a
local HOST_INFO = "npcx_xrr_test_host"
local LOCAL_INFO = "npcx_xrr_test_local"

local function obj(id) return id and level.object_by_id(id) end

local function alive(id)
    local object = obj(id)
    return object ~= nil and object:alive()
end

local function dead(id)
    local object = obj(id)
    return object ~= nil and not object:alive()
end

local function peer_nick_and_avatar()
    local players = XrrPlayers()
    for i = 1, players:GetPeerCount() do
        if not players:IsPeerHostAt(i) then
            return players:GetPeerNicknameAt(i), players:GetPeerLocalIdAt(i)
        end
    end
end

local function host_avatar()
    local players = XrrPlayers()
    for i = 1, players:GetPeerCount() do
        if players:IsPeerHostAt(i) then return players:GetPeerLocalIdAt(i) end
    end
end

local function spawn_ahead(section, dist, angle)
    local actor = db.actor
    local dir = vector_rotate_y(actor:direction(), angle)
    local lvid = level.vertex_in_direction(actor:level_vertex_id(), dir, dist)
    local se = alife():create(section, level.vertex_position(lvid), lvid, actor:game_vertex_id())
    return se and se.id
end

-- The sorted item sections, so a swapped item fails as well as a missing one.
local function inventory_key(id)
    local object = obj(id)
    if not object then return "<no object>" end
    local sections = {}
    object:iterate_inventory(function(_, item) sections[#sections + 1] = item:section() end, object)
    table.sort(sections)
    -- Prefixed: an empty inventory must not read as "not sent yet".
    return "inv:" .. table.concat(sections, ",")
end

local function in_roster(id)
    local mirrors = XrrMirrors()
    for i = 0, mirrors:CompanionCount() - 1 do
        if mirrors:CompanionIdAt(i) == id then return true end
    end
    return false
end

return {
    save    = "test_place",
    timeout = 300,

    host = function(t)
        local nick, avatar
        t.wait_until(function()
            nick, avatar = peer_nick_and_avatar()
            local object = obj(avatar)
            return object and t.flat_distance(object:position(), db.actor:position()) < 15
        end, 90, "the peer's avatar next to the host")

        local plain_id = spawn_ahead("sim_default_stalker_0", 7, -30)
        local companion_id = spawn_ahead("sim_default_stalker_0", 7, 30)
        if not (plain_id and companion_id) then t.fail("spawn failed: " .. tostring(plain_id) .. "," .. tostring(companion_id)) end
        t.wait_until(function() return alive(plain_id) and alive(companion_id) end, 30, "the stalkers online")
        for _, id in ipairs({ plain_id, companion_id }) do
            obj(id):force_set_goodwill(5000, db.actor)
            obj(id):force_set_goodwill(5000, obj(avatar))
        end
        obj(companion_id):give_info_portion("npcx_is_companion")

        XrrPlayers():SetPeerVarOf(nick, VAR, plain_id .. "," .. companion_id)
        t.wait_until(function() return XrrPlayers():GetPeerVarOf(nick, DONE) == "listed" end, 90, "the peer to list the companion")

        obj(plain_id):kill(db.actor)
        obj(companion_id):kill(db.actor)
        t.wait_until(function() return dead(plain_id) and dead(companion_id) end, 10, "the host's kills")
        obj(plain_id):give_info_portion(HOST_INFO)
        t.check(obj(plain_id):has_info(HOST_INFO), "host gave an npcx_ info to its corpse")
        -- Die()'s ammo destroys are events: let them land before counting.
        t.wait(2)
        XrrPlayers():SetPeerVarOf(nick, INV, inventory_key(plain_id))

        t.wait_until(function() return XrrPlayers():GetPeerVarOf(nick, DONE) == "done" end, 90, "the peer's checks")
        XrrPlayers():SetPeerVarOf(nick, VAR, "")
        XrrPlayers():SetPeerVarOf(nick, DONE, "")
        XrrPlayers():SetPeerVarOf(nick, INV, "")
    end,

    peer = function(t)
        local host_avatar_id = host_avatar()
        t.check(host_avatar_id ~= nil, "host avatar found", tostring(host_avatar_id))
        t.cmd("xrr_goto " .. host_avatar_id)

        local ids
        t.wait_until(function()
            local ids_text = XrrPlayers():GetPeerVar(VAR)
            if ids_text == "" then return false end
            ids = {}
            for digits in ids_text:gmatch("%d+") do ids[#ids + 1] = tonumber(digits) end
            return #ids == 2
        end, 120, "the host's stalker ids")
        local plain_id, companion_id = ids[1], ids[2]

        t.wait_until(function() return alive(plain_id) and in_roster(companion_id) end, 60, "the companion in the roster")
        t.check(not in_roster(plain_id), "a plain stalker is not a companion")
        -- spawn_supplies mints the host's bolt as the NPC comes online.
        local live = inventory_key(plain_id)
        for _ = 1, 10 do
            if live:find("bolt", 1, true) then break end
            t.wait(1)
            live = inventory_key(plain_id)
        end
        t.check(live:find("bolt", 1, true) ~= nil, "the live mirror holds the host's bolt", live)
        XrrPlayers():SetPeerVar(DONE, "listed")

        t.wait_until(function() return dead(plain_id) and dead(companion_id) end, 30, "the host's kills to reach the mirrors")
        t.wait(3)
        t.check(not in_roster(companion_id), "a dead companion leaves the roster")

        t.wait_until(function() return obj(plain_id):has_info(HOST_INFO) end, 20, "the host's info on the corpse")
        t.check(true, "the host's npcx_ info reached the corpse")

        obj(plain_id):give_info_portion(LOCAL_INFO)
        t.wait(1)
        t.check(not obj(plain_id):has_info(LOCAL_INFO), "a local npcx_ write on the corpse is refused")

        obj(plain_id):invulnerable(true)
        t.check(not obj(plain_id):invulnerable(), "a local invulnerable flag on the corpse is refused")

        local st = db.storage[plain_id]
        t.log("corpse logic scheme: " .. tostring(st and st.active_scheme) .. " section: " .. tostring(st and st.active_section))

        local want
        t.wait_until(function()
            want = XrrPlayers():GetPeerVar(INV)
            return want ~= ""
        end, 30, "the host's corpse inventory")
        local have = inventory_key(plain_id)
        for _ = 1, 15 do
            if have == want then break end
            t.wait(1)
            have = inventory_key(plain_id)
        end
        t.check(have == want, "the corpse holds the host's items", "host=" .. want .. " peer=" .. have)

        XrrPlayers():SetPeerVar(DONE, "done")
        t.wait(3)
    end,
}

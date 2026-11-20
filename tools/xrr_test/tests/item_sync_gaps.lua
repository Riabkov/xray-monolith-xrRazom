-- Host + peer: two item facts for entities the a-life registry never holds.
-- Run with -Peer. The host kills a stalker by the peer and drops its engine bolt
-- (unregistered, like Painter of the Zone's gore debris) out of the corpse: the peer's
-- copy must land on the ground at the host's id. Then the peer, inside the chain
-- window, creates an ammo box straight into that corpse (Craft From Stashes'
-- remainder): the host must hold it at the peer's id, in the corpse, with its count.
local VAR = "xrr_test_ids"     -- host -> peer: "stalker,bolt"
local DONE = "xrr_test_peer"   -- peer -> host: "held", then "ammo:<id>"
local AMMO = "ammo_9x18_fmj"
local AMMO_COUNT = 7

local function obj(id) return id and level.object_by_id(id) end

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

local function held_bolt(id)
    local object = obj(id)
    if not object then return end
    local found
    object:iterate_inventory(function(_, item)
        if not found and item:section() == "bolt" then found = item:id() end
    end, object)
    return found
end

local function parent_id(id)
    local object = obj(id)
    local parent = object and object:parent()
    return parent and parent:id()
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

        local npc = spawn_ahead("sim_default_stalker_0", 6, 0)
        if not npc then t.fail("stalker spawn failed") end
        local bolt
        t.wait_until(function()
            bolt = obj(npc) and obj(npc):alive() and held_bolt(npc)
            return bolt ~= nil
        end, 30, "the stalker online with its engine bolt")
        t.check(alife_object(bolt) == nil, "the engine bolt has no registry row", tostring(bolt))
        XrrPlayers():SetPeerVarOf(nick, VAR, npc .. "," .. bolt)
        t.wait_until(function() return XrrPlayers():GetPeerVarOf(nick, DONE) == "held" end, 90,
            "the peer to hold the bolt in its mirror")

        obj(npc):kill(db.actor)
        t.wait_until(function() return obj(npc) and not obj(npc):alive() end, 10, "the kill")
        t.wait(2)

        local parent = parent_id(bolt)
        t.log("bolt " .. bolt .. " parent after death: " .. tostring(parent))
        if parent == npc then obj(npc):drop_item(obj(bolt)) end
        t.wait_until(function() return obj(bolt) ~= nil and parent_id(bolt) == nil end, 10, "the bolt on the ground here")

        local ammo
        t.wait_until(function()
            ammo = tonumber(XrrPlayers():GetPeerVarOf(nick, DONE):match("^ammo:(%d+)$"))
            return ammo ~= nil
        end, 60, "the peer's window create")
        t.wait_until(function() return obj(ammo) ~= nil end, 15, "the peer's ammo box on the host")
        local object = obj(ammo)
        t.check(object:section() == AMMO, "the promoted entity is the peer's section", object:section())
        t.check(parent_id(ammo) == npc, "the promoted box sits in the corpse", tostring(parent_id(ammo)))
        t.check(object:ammo_get_count() == AMMO_COUNT, "the promoted box keeps its count", tostring(object:ammo_get_count()))

        XrrPlayers():SetPeerVarOf(nick, VAR, "")
        XrrPlayers():SetPeerVarOf(nick, DONE, "")
    end,

    peer = function(t)
        local host_avatar_id = host_avatar()
        t.check(host_avatar_id ~= nil, "host avatar found", tostring(host_avatar_id))
        t.cmd("xrr_goto " .. host_avatar_id)

        local npc, bolt
        t.wait_until(function()
            local npc_digits, bolt_digits = XrrPlayers():GetPeerVar(VAR):match("^(%d+),(%d+)$")
            npc, bolt = tonumber(npc_digits), tonumber(bolt_digits)
            return npc ~= nil
        end, 150, "the host's stalker and bolt ids")

        t.wait_until(function() return parent_id(bolt) == npc end, 30, "the bolt in the live mirror")
        XrrPlayers():SetPeerVar(DONE, "held")

        t.wait_until(function() return obj(bolt) ~= nil and parent_id(bolt) == nil end, 15,
            "the dropped bolt on the ground here")
        t.check(true, "the host's dropped bolt left the corpse here")

        local corpse = obj(npc)
        t.check(corpse ~= nil and not corpse:alive(), "the corpse is here")
        XrrNet():SetPeerChainWindow(true)
        local ok, se = pcall(alife().create_ammo, alife(), AMMO, corpse:position(), corpse:level_vertex_id(),
                             corpse:game_vertex_id(), npc, AMMO_COUNT)
        XrrNet():SetPeerChainWindow(false)
        t.check(ok and se ~= nil, "the window create went through", tostring(se))
        if not (ok and se) then return end

        t.wait_until(function() return obj(se.id) ~= nil end, 10, "the local ammo box")
        t.check(parent_id(se.id) == npc, "the local box sits in the corpse", tostring(parent_id(se.id)))
        XrrPlayers():SetPeerVar(DONE, "ammo:" .. se.id)
        t.wait(5)
    end,
}

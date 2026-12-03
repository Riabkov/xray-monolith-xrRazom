-- Host + peer (-Peer), save "test_place": an se_save_var on a live NPC's SLOTTED weapon reaches
-- the peer, read on the same id in the NPC's mirror. A bandage in the same NPC's ruck is the
-- control: the ruck was voiced before the slotted case was. The NPC stays alive and friendly:
-- a corpse is a container, which takes the container path instead.
local PHASE  = "xrr_t_ins_phase"     -- host -> peer: "<name>|<npc>,<weapon>,<ruck item>"
local RESULT = "xrr_t_ins_result"    -- peer -> host: "<name>|ok" or "<name>|<what failed>"
local SE_KEY = "xrr_t_ins_se"
local STALKER = "sim_default_stalker_0"
local RUCK_ITEM = "bandage"
local WEAPON_SLOTS = { 2, 3 }
local SLOT_VALUE, RUCK_VALUE = "slot", "ruck"

local function obj(id) return id and level.object_by_id(id) end

local function parent_id(id)
    local object = obj(id)
    local parent = object and object:parent()
    return parent and parent:id()
end

local function peer_nick_and_avatar()
    local players = XrrPlayers()
    for i = 1, players:GetPeerCount() do
        if not players:IsPeerHostAt(i) then return players:GetPeerNicknameAt(i), players:GetPeerLocalIdAt(i) end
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

-- item_in_slot, not the inventory walk: a hit is provably out of the ruck.
local function slotted_weapon(npc)
    for _, slot in ipairs(WEAPON_SLOTS) do
        local item = npc:item_in_slot(slot)
        if item and item:is_weapon() then return item:id(), slot end
    end
end

local function split_ids(text)
    local ids = {}
    for digits in (text or ""):gmatch("%d+") do ids[#ids + 1] = tonumber(digits) end
    return ids
end

local function holds_within(t, cond, sec, what)
    local from = time_global()
    local held = false
    t.wait_until(function()
        held = cond()
        return held or time_global() - from >= sec * 1000
    end, sec + 5, what)
    return held
end

-- Host

local function host_phase(t, nick, name, payload, timeout)
    local players = XrrPlayers()
    players:SetPeerVarOf(nick, RESULT, "")
    players:SetPeerVarOf(nick, PHASE, name .. "|" .. (payload or ""))
    t.wait_until(function()
        return players:GetPeerVarOf(nick, RESULT):find("^" .. name .. "|") ~= nil
    end, timeout or 90, "the peer's verdict on " .. name)
    local verdict = players:GetPeerVarOf(nick, RESULT)
    t.check(verdict == name .. "|ok", "peer: " .. name, verdict)
end

-- Peer

local function peer_wait_phase(t, name, timeout)
    local payload
    t.wait_until(function()
        local phase_name, rest = XrrPlayers():GetPeerVar(PHASE):match("^([^|]+)|(.*)$")
        if phase_name == name then payload = rest return true end
        return false
    end, timeout or 180, "the host's " .. name .. " phase")
    return payload
end

local function peer_report(name, bad)
    XrrPlayers():SetPeerVar(RESULT, name .. "|" .. (#bad == 0 and "ok" or table.concat(bad, "; ")))
end

local function expect(t, bad, cond, name, detail)
    if not t.check(cond, name, detail) then bad[#bad + 1] = name .. " " .. tostring(detail) end
end

return {
    save    = "test_place",
    timeout = 300,

    host = function(t)
        local players = XrrPlayers()
        local nick, avatar, npc
        t.defer(function()
            if npc and alife_object(npc) then xrr_release_entity(npc) end
            if nick then
                players:SetPeerVarOf(nick, PHASE, "")
                players:SetPeerVarOf(nick, RESULT, "")
            end
        end)
        t.wait_until(function()
            nick, avatar = peer_nick_and_avatar()
            local object = obj(avatar)
            return object and t.flat_distance(object:position(), db.actor:position()) < 15
        end, 120, "the peer's avatar next to the host")
        t.clear_hostiles()

        npc = spawn_ahead(STALKER, 5, 0)
        if not npc then t.fail("stalker spawn failed") end
        local weapon, slot
        t.wait_until(function()
            local npc_obj = obj(npc)
            if not (npc_obj and npc_obj:alive()) then return false end
            weapon, slot = slotted_weapon(npc_obj)
            return weapon ~= nil
        end, 30, "the stalker online with a slotted weapon")
        local npc_obj = obj(npc)
        npc_obj:force_set_goodwill(5000, db.actor)
        npc_obj:force_set_goodwill(5000, obj(avatar))
        local ruck_se = alife_create_item(RUCK_ITEM, npc_obj)
        if not ruck_se then t.fail(RUCK_ITEM .. " not created on the stalker") end
        local ruck = ruck_se.id
        t.wait_until(function() return parent_id(ruck) == npc end, 15, "the " .. RUCK_ITEM .. " in the stalker's ruck")
        t.log(string.format("stalker %d: %s in slot %d (id %d), %s in the ruck (id %d)",
            npc, obj(weapon):section(), slot, weapon, RUCK_ITEM, ruck))
        local ids = npc .. "," .. weapon .. "," .. ruck

        host_phase(t, nick, "held", ids, 90)
        se_save_var(weapon, nil, SE_KEY, SLOT_VALUE)
        se_save_var(ruck, nil, SE_KEY, RUCK_VALUE)
        local still = npc_obj:item_in_slot(slot)
        t.check(still ~= nil and still:id() == weapon, "host: the weapon is still slotted when written",
            still and tostring(still:id()) or "empty slot")
        host_phase(t, nick, "check", ids, 60)
        t.check(obj(npc) ~= nil and obj(npc):alive(), "host: the stalker stayed alive through the check")
    end,

    peer = function(t)
        local host_avatar_id = host_avatar()
        t.check(host_avatar_id ~= nil, "host avatar found", tostring(host_avatar_id))
        t.cmd("xrr_goto " .. host_avatar_id)

        local ids = split_ids(peer_wait_phase(t, "held"))
        local npc, weapon, ruck = ids[1], ids[2], ids[3]
        local bad = {}
        local mirrored = holds_within(t, function()
            return obj(npc) ~= nil and parent_id(weapon) == npc and parent_id(ruck) == npc
        end, 60, "the stalker's mirror with both items")
        expect(t, bad, mirrored, "the mirror holds the weapon and the ruck item at the host's ids",
            string.format("npc %s, weapon parent %s, ruck parent %s", tostring(obj(npc) ~= nil),
                tostring(parent_id(weapon)), tostring(parent_id(ruck))))
        t.log(string.format("weapon %d: a-life record here %s", weapon, tostring(alife_object(weapon) ~= nil)))
        peer_report("held", bad)

        peer_wait_phase(t, "check")
        bad = {}
        local ruck_ok = holds_within(t, function() return se_load_var(ruck, nil, SE_KEY) == RUCK_VALUE end, 5,
            "the ruck item's se key")
        expect(t, bad, ruck_ok, "control: the ruck item's se key arrived", tostring((se_load_var(ruck, nil, SE_KEY))))
        local slot_ok = holds_within(t, function() return se_load_var(weapon, nil, SE_KEY) == SLOT_VALUE end, 5,
            "the slotted weapon's se key")
        expect(t, bad, slot_ok, "the slotted weapon's se key arrived", tostring((se_load_var(weapon, nil, SE_KEY))))
        expect(t, bad, parent_id(weapon) == npc, "the weapon is still in the mirror at the same id",
            tostring(parent_id(weapon)))
        peer_report("check", bad)
        t.wait(3)
    end,
}

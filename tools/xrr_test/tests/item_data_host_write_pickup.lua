-- Host + peer (-Peer): the host writes an se key and a test-declared m_data key on a gun, the
-- peer takes the gun, and both halves are equal on both machines afterwards.
--   box   a pistol in the host's box, taken from the box
--   npc   a live stalker's slotted weapon, written while slotted; the stalker is then killed and
--         the gun taken from the corpse or the ground (a live NPC's gun can only be bought)
local PHASE  = "xrr_t_ihwp_phase"     -- host -> peer: "<name>|<payload>"
local RESULT = "xrr_t_ihwp_result"    -- peer -> host: "<name>|ok" or "<name>|<what failed>"
local SE_KEY = "xrr_t_ihwp_se"
local MD_KEY = "xrr_t_ihwp_md"
local BOX = "inventory_box"
local BOX_GUN = "wpn_pm"
local STALKER = "sim_default_stalker_0"
local WEAPON_SLOTS = { 2, 3 }
local WANT = {
    box = { se = "box_gun", md = 11 },
    npc = { se = "npc_gun", md = 22 },
}

local function obj(id) return id and level.object_by_id(id) end

local function parent_of(id)
    local se = id and alife_object(id)
    return se and se.parent_id
end

local function parent_id(id)
    local object = obj(id)
    local parent = object and object:parent()
    return parent and parent:id()
end

local function held_by_actor(id) return parent_id(id) == db.actor:id() end

local function mdata_of(id)
    local tbl = alife_storage_manager.get_state()[MD_KEY]
    return tbl and tbl[id]
end

local function write_mdata(id, value)
    local state = alife_storage_manager.get_state()
    state[MD_KEY] = state[MD_KEY] or {}
    state[MD_KEY][id] = value
end

local function declare()
    xrr_item_mdata.declare(MD_KEY)
end

local function undeclare()
    local manifest = xrr_item_mdata.manifest
    for i = #manifest, 1, -1 do
        if manifest[i].key == MD_KEY then table.remove(manifest, i) end
    end
    alife_storage_manager.get_state()[MD_KEY] = nil
end

-- "<se>:<md>", what this machine holds for the id.
local function state_of(id)
    return tostring((se_load_var(id, nil, SE_KEY))) .. ":" .. tostring(mdata_of(id))
end

local function wanted(want) return want.se .. ":" .. want.md end

local function peer_slot()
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

-- Two voices: the se write marks the item itself, the m_data write needs the explicit mark.
local function host_write(t, id, want)
    se_save_var(id, nil, SE_KEY, want.se)
    t.wait(1)
    write_mdata(id, want.md)
    XrrWorld():MarkSeObjectDirty(id)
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

local function take(t, bad, id, label)
    local object = obj(id)
    expect(t, bad, object ~= nil, label .. ": the gun is here to take", tostring(id))
    if not object then return end
    t.log(label .. ": taking from " .. tostring(parent_id(id) or "the ground"))
    db.actor:take_item(object)
    expect(t, bad, holds_within(t, function() return held_by_actor(id) end, 20, label .. ": the take"),
        label .. ": the gun is in our inventory at the host's id", tostring(parent_id(id)))
end

return {
    save    = "test_place",
    timeout = 420,

    host = function(t)
        declare()
        local players = XrrPlayers()
        local nick, avatar
        local box, box_gun, npc, npc_gun
        t.defer(function()
            for _, id in ipairs({ box_gun, npc_gun }) do
                if id and alife_object(id) and players:IsPlayerDummy(parent_of(id) or 65535) then alife_release_id(id) end
            end
            if box and alife_object(box) and alife_object(box):section_name() == BOX then alife_release_id(box) end
            if npc and alife_object(npc) then xrr_release_entity(npc) end
            undeclare()
            if nick then
                players:SetPeerVarOf(nick, PHASE, "")
                players:SetPeerVarOf(nick, RESULT, "")
            end
        end)
        t.wait_until(function()
            nick, avatar = peer_slot()
            local object = obj(avatar)
            return object and t.flat_distance(object:position(), db.actor:position()) < 15
        end, 120, "the peer's avatar next to the host")
        t.clear_hostiles()
        t.wait_until(xrr_item_mdata_ready, 30, "this machine's ItemMData prime")
        host_phase(t, nick, "start")

        local actor = db.actor
        local pos = actor:position()
        local box_se = alife_create(BOX, vector():set(pos.x + 1.5, pos.y, pos.z), actor:level_vertex_id(), actor:game_vertex_id())
        if not box_se then t.fail("box not created") end
        box = box_se.id
        local gun_se = alife_create_item(BOX_GUN, box_se)
        if not gun_se then t.fail(BOX_GUN .. " not created in the box") end
        box_gun = gun_se.id
        npc = spawn_ahead(STALKER, 4, 30)
        if not npc then t.fail("stalker spawn failed") end
        local slot
        t.wait_until(function()
            local npc_obj = obj(npc)
            if not (obj(box_gun) and npc_obj and npc_obj:alive()) then return false end
            npc_gun, slot = slotted_weapon(npc_obj)
            return npc_gun ~= nil
        end, 30, "the box gun and the stalker's slotted weapon online")
        obj(npc):force_set_goodwill(5000, actor)
        obj(npc):force_set_goodwill(5000, obj(avatar))
        t.log(string.format("box gun %d; stalker %d holds %s in slot %d (id %d)",
            box_gun, npc, obj(npc_gun):section(), slot, npc_gun))
        local ids = table.concat({ box, box_gun, npc, npc_gun }, ",")
        host_phase(t, nick, "held", ids)

        host_write(t, box_gun, WANT.box)
        host_write(t, npc_gun, WANT.npc)
        local still = obj(npc):item_in_slot(slot)
        t.check(still ~= nil and still:id() == npc_gun, "host: the stalker's gun was slotted when written",
            still and tostring(still:id()) or "empty slot")
        host_phase(t, nick, "stored", ids, 60)

        host_phase(t, nick, "take_box", tostring(box_gun), 60)
        t.check(holds_within(t, function() return parent_of(box_gun) == avatar end, 15, "the box gun in the avatar"),
            "host: the box gun moved into the peer's avatar", tostring(parent_of(box_gun)))

        obj(npc):kill(actor)
        t.wait_until(function() return obj(npc) and not obj(npc):alive() end, 10, "the kill")
        t.wait(2)   -- a death drop lands as an event
        t.log("npc gun after the kill: parent " .. tostring(parent_of(npc_gun)))
        host_phase(t, nick, "take_npc", tostring(npc_gun), 60)
        t.check(holds_within(t, function() return parent_of(npc_gun) == avatar end, 15, "the npc gun in the avatar"),
            "host: the stalker's gun moved into the peer's avatar", tostring(parent_of(npc_gun)))

        local here = { box = state_of(box_gun), npc = state_of(npc_gun) }
        t.check(here.box == wanted(WANT.box), "host: the box gun's state after the take", here.box)
        t.check(here.npc == wanted(WANT.npc), "host: the stalker's gun's state after the take", here.npc)
        host_phase(t, nick, "compare", box_gun .. "=" .. here.box .. "," .. npc_gun .. "=" .. here.npc)
    end,

    peer = function(t)
        declare()
        t.defer(undeclare)
        local host_avatar_id = host_avatar()
        t.check(host_avatar_id ~= nil, "host avatar found", tostring(host_avatar_id))
        t.cmd("xrr_goto " .. host_avatar_id)
        t.wait_until(xrr_item_mdata_ready, 60, "this machine's ItemMData prime")
        peer_wait_phase(t, "start")
        peer_report("start", {})

        local ids = split_ids(peer_wait_phase(t, "held"))
        local box, box_gun, npc, npc_gun = ids[1], ids[2], ids[3], ids[4]
        local bad = {}
        local here = holds_within(t, function()
            return parent_id(box_gun) == box and parent_id(npc_gun) == npc
        end, 60, "both guns here")
        expect(t, bad, here, "both guns are here at the host's ids",
            string.format("box gun parent %s, npc gun parent %s", tostring(parent_id(box_gun)), tostring(parent_id(npc_gun))))
        peer_report("held", bad)

        peer_wait_phase(t, "stored")
        bad = {}
        for label, gun in pairs({ box = box_gun, npc = npc_gun }) do
            local want = wanted(WANT[label])
            local arrived = holds_within(t, function() return state_of(gun) == want end, 20, label .. " gun's state")
            expect(t, bad, arrived, label .. ": both halves arrived before the take", state_of(gun))
        end
        peer_report("stored", bad)

        peer_wait_phase(t, "take_box")
        bad = {}
        take(t, bad, box_gun, "box")
        peer_report("take_box", bad)

        peer_wait_phase(t, "take_npc")
        bad = {}
        holds_within(t, function() return obj(npc) ~= nil and not obj(npc):alive() end, 15, "the corpse here")
        t.wait(2)
        take(t, bad, npc_gun, "npc")
        peer_report("take_npc", bad)

        local payload = peer_wait_phase(t, "compare")
        bad = {}
        for id_text, host_state in payload:gmatch("(%d+)=([^,]+)") do
            local id = tonumber(id_text)
            local label = id == box_gun and "box" or "npc"
            expect(t, bad, state_of(id) == wanted(WANT[label]), label .. ": the state the host wrote, after the take",
                state_of(id))
            expect(t, bad, state_of(id) == host_state, label .. ": equal on both machines",
                "here " .. state_of(id) .. ", host " .. host_state)
        end
        peer_report("compare", bad)
        t.wait(3)
    end,
}

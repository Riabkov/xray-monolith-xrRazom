-- Host + peer (-Peer): a received item blob replaces the se keys it lacks. On a box item the host
-- writes a and b, deletes b, then deletes a, its last key: the peer follows each step and announces
-- the clear. The peer then takes the item while the host's take handler writes a key (a host write
-- pending at the handoff): the taker's check proves the flush, and the host's check that the key
-- survives the taker's ADD would pass under merge too. As the holder, the peer writes a and b,
-- deletes b, then a: the host follows and announces the clear.
-- Not covered: the cut's flush after a live state (needs a rejoin under writes); a parked parented
-- spawn over a present entity; a forwarded MUTATE whose sender no longer holds the item; the
-- chain-window crossing; an avatar copy with no client object; the ADD forward to a third player;
-- PeerDb keeping the m_data pair across a respawn's pre-prime ADDs (the post-prime inventory report
-- rewrites the rows anyway, so only a save inside that window would show it).
local PHASE  = "xrr_t_sdr_phase"     -- host -> peer: "<name>|<payload>"
local RESULT = "xrr_t_sdr_result"    -- peer -> host: "<name>|ok" or "<name>|<what failed>"
local CALLBACK = "xrr_on_item_data_applied"
local KEY_A, KEY_B = "xrr_t_sdr_a", "xrr_t_sdr_b"
local TAKE_KEY = "xrr_t_sdr_take"
local ITEM = "bandage"
local BOX  = "inventory_box"

-- id -> number of xrr_on_item_data_applied calls on this machine.
local applied = {}

local function on_item_data_applied(id)
    applied[id] = (applied[id] or 0) + 1
end

local function applied_count(id) return applied[id] or 0 end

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

-- "<a>,<b>,<take>" as this machine holds them.
local function keys_of(id)
    return tostring((se_load_var(id, nil, KEY_A))) .. "," .. tostring((se_load_var(id, nil, KEY_B))) .. ","
        .. tostring((se_load_var(id, nil, TAKE_KEY)))
end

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

local function holds_within(t, cond, sec, what)
    local from = time_global()
    local held = false
    t.wait_until(function()
        held = cond()
        return held or time_global() - from >= sec * 1000
    end, sec + 5, what)
    return held
end

local function keys_become(t, id, want, sec, what)
    return holds_within(t, function() return keys_of(id) == want end, sec, what)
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
    timeout = 480,

    host = function(t)
        RegisterScriptCallback(CALLBACK, on_item_data_applied)
        local players = XrrPlayers()
        local nick, avatar, box, item
        local function on_take(_, taken_id)
            if taken_id == item then se_save_var(item, nil, TAKE_KEY, "taken") end
        end
        t.defer(function()
            UnregisterScriptCallback(CALLBACK, on_item_data_applied)
            UnregisterScriptCallback("xrr_on_peer_item_take", on_take)
            local se = item and alife_object(item)
            if se and se:section_name() == ITEM then alife_release_id(item) end
            if box and alife_object(box) and alife_object(box):section_name() == BOX then alife_release_id(box) end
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

        local actor = db.actor
        local pos = actor:position()
        local box_se = alife_create(BOX, vector():set(pos.x + 1.5, pos.y, pos.z), actor:level_vertex_id(), actor:game_vertex_id())
        if not box_se then t.fail("box not created") end
        box = box_se.id
        local item_se = alife_create_item(ITEM, box_se)
        if not item_se then t.fail(ITEM .. " not created in the box") end
        item = item_se.id
        t.wait_until(function() return obj(box) and obj(item) end, 30, "the box and its " .. ITEM .. " online")
        host_phase(t, nick, "ready", box .. "," .. item)

        -- The host authors a box item.
        se_save_var(item, nil, KEY_A, "a")
        se_save_var(item, nil, KEY_B, "b")
        host_phase(t, nick, "two", tostring(item), 60)
        se_save_var(item, nil, KEY_B, nil)
        host_phase(t, nick, "drop", tostring(item), 60)
        se_save_var(item, nil, KEY_A, nil)
        host_phase(t, nick, "clear", tostring(item), 60)

        RegisterScriptCallback("xrr_on_peer_item_take", on_take)
        host_phase(t, nick, "take", tostring(item), 60)
        t.check(holds_within(t, function() return parent_of(item) == avatar end, 15, "the item in the avatar"),
            "host: the item moved into the peer's avatar", tostring(parent_of(item)))
        t.wait(5)   -- the taker's ADD carries its blob
        t.check(se_load_var(item, nil, TAKE_KEY) == "taken", "take: the take handler's write survived the taker's ADD",
            keys_of(item))

        -- The peer authors the item it holds.
        host_phase(t, nick, "hold_two", tostring(item), 60)
        t.check(keys_become(t, item, "a,b,taken", 15, "the holder's two keys"), "hold_two: the holder's keys arrived",
            keys_of(item))
        host_phase(t, nick, "hold_drop", tostring(item), 60)
        t.check(keys_become(t, item, "a,nil,nil", 15, "the holder's deletes"), "hold_drop: the holder's deletes arrived",
            keys_of(item))
        local before = applied_count(item)
        host_phase(t, nick, "hold_clear", tostring(item), 60)
        t.check(keys_become(t, item, "nil,nil,nil", 15, "the holder's clear"), "hold_clear: the last key's delete arrived",
            keys_of(item))
        t.check(applied_count(item) > before, "hold_clear: announced here", applied_count(item) - before .. " call(s)")
        t.check(parent_of(item) == avatar, "hold_clear: the item is still the peer's", tostring(parent_of(item)))
    end,

    peer = function(t)
        RegisterScriptCallback(CALLBACK, on_item_data_applied)
        t.defer(function() UnregisterScriptCallback(CALLBACK, on_item_data_applied) end)
        local host_avatar_id = host_avatar()
        t.check(host_avatar_id ~= nil, "host avatar found", tostring(host_avatar_id))
        t.cmd("xrr_goto " .. host_avatar_id)
        t.wait_until(xrr_item_mdata_ready, 60, "this machine's ItemMData prime")

        local box, item = peer_wait_phase(t, "ready"):match("^(%d+),(%d+)$")
        box, item = tonumber(box), tonumber(item)
        local bad = {}
        expect(t, bad, holds_within(t, function() return parent_id(item) == box end, 30, "the box's " .. ITEM .. " here"),
            "the " .. ITEM .. " is in our box at the host's id", tostring(parent_id(item)))
        peer_report("ready", bad)

        peer_wait_phase(t, "two")
        bad = {}
        expect(t, bad, keys_become(t, item, "a,b,nil", 15, "both keys"), "two: both host keys arrived", keys_of(item))
        peer_report("two", bad)

        peer_wait_phase(t, "drop")
        bad = {}
        expect(t, bad, keys_become(t, item, "a,nil,nil", 15, "b gone"), "drop: the host's delete arrived", keys_of(item))
        t.wait(2)
        -- Before the report: the clear's blob may land before the phase does.
        local before = applied_count(item)
        peer_report("drop", bad)

        peer_wait_phase(t, "clear")
        bad = {}
        expect(t, bad, keys_become(t, item, "nil,nil,nil", 15, "a gone"), "clear: the last key's delete arrived",
            keys_of(item))
        expect(t, bad, holds_within(t, function() return applied_count(item) > before end, 5, "the clear's callback"),
            "clear: announced here", applied_count(item) - before .. " call(s)")
        peer_report("clear", bad)

        peer_wait_phase(t, "take")
        bad = {}
        local object = obj(item)
        expect(t, bad, object ~= nil, "take: the item is here to take", tostring(item))
        if object then
            db.actor:take_item(object)
            expect(t, bad, holds_within(t, function() return parent_id(item) == db.actor:id() end, 20, "the take"),
                "take: the item is in our inventory at the host's id", tostring(parent_id(item)))
            expect(t, bad, keys_become(t, item, "nil,nil,taken", 15, "the take handler's key"),
                "take: the host's write at the handoff reached the taker", keys_of(item))
        end
        peer_report("take", bad)

        peer_wait_phase(t, "hold_two")
        se_save_var(item, nil, KEY_A, "a")
        se_save_var(item, nil, KEY_B, "b")
        peer_report("hold_two", {})

        peer_wait_phase(t, "hold_drop")
        se_save_var(item, nil, KEY_B, nil)
        se_save_var(item, nil, TAKE_KEY, nil)
        peer_report("hold_drop", {})

        peer_wait_phase(t, "hold_clear")
        se_save_var(item, nil, KEY_A, nil)
        peer_report("hold_clear", {})
        t.wait(3)
    end,
}

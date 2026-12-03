-- Host + peer (-Peer), save "test_place": xrr_patch_se_store.hold_voice. With a filter on one se
-- key holding back every "held_*" value, on a bandage in the host's box:
--   first    a plain write reaches the peer (the channel works for this item)
--   held     a held write is stored on the host and does not reach the peer
--   second   the next plain write reaches the peer
--   rides    a held write then rides the next voice of the same item, here another key's: the
--            blob is the item's whole se_object, so what a filter holds back is late, not lost
local PHASE  = "xrr_t_svh_phase"     -- host -> peer: "<name>|<item id>|<value>"
local RESULT = "xrr_t_svh_result"    -- peer -> host: "<name>|ok" or "<name>|<what failed>"
local KEY       = "xrr_t_svh_key"
local OTHER_KEY = "xrr_t_svh_other"
local ITEM = "bandage"
local BOX  = "inventory_box"
local ABSENT_SEC = 4

local function obj(id) return id and level.object_by_id(id) end

local function is_held(_, value) return type(value) == "string" and value:find("^held_") ~= nil end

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
    end, timeout or 60, "the peer's verdict on " .. name)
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

local function arrives(t, id, key, value)
    return holds_within(t, function() return se_load_var(id, nil, key) == value end, 15, key .. " = " .. value)
end

-- Every check for `sec`: false if the value ever showed up.
local function stays_away(t, id, key, value, sec)
    local from = time_global()
    local seen = false
    t.wait_until(function()
        if se_load_var(id, nil, key) == value then seen = true end
        return time_global() - from >= sec * 1000
    end, sec + 5, key .. " kept away")
    return not seen
end

return {
    save    = "test_place",
    timeout = 300,

    host = function(t)
        local players = XrrPlayers()
        local nick, avatar, box, item
        t.defer(function()
            xrr_patch_se_store.hold_voice(KEY, nil)
            if item and alife_object(item) and alife_object(item):section_name() == ITEM then alife_release_id(item) end
            if box and alife_object(box) and alife_object(box):section_name() == BOX then alife_release_id(box) end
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
        xrr_patch_se_store.hold_voice(KEY, is_held)

        local actor = db.actor
        local pos = actor:position()
        local box_se = alife_create(BOX, vector():set(pos.x + 1.5, pos.y, pos.z), actor:level_vertex_id(), actor:game_vertex_id())
        if not box_se then t.fail("box not created") end
        box = box_se.id
        local item_se = alife_create_item(ITEM, box_se)
        if not item_se then t.fail(ITEM .. " not created in the box") end
        item = item_se.id
        t.wait_until(function() return obj(box) and obj(item) end, 30, "the box and its " .. ITEM .. " online")
        host_phase(t, nick, "ready", box .. "|" .. item)

        local function step(name, key, value)
            se_save_var(item, nil, key, value)
            t.check(se_load_var(item, nil, key) == value, "host: " .. name .. " stored here", tostring((se_load_var(item, nil, key))))
            host_phase(t, nick, name, item .. "|" .. value)
        end
        step("first", KEY, "first")
        step("held", KEY, "held_1")
        step("second", KEY, "second")
        se_save_var(item, nil, KEY, "held_2")
        step("rides", OTHER_KEY, "other")
    end,

    peer = function(t)
        local host_avatar_id = host_avatar()
        t.check(host_avatar_id ~= nil, "host avatar found", tostring(host_avatar_id))
        t.cmd("xrr_goto " .. host_avatar_id)

        local box, item = peer_wait_phase(t, "ready"):match("^(%d+)|(%d+)$")
        box, item = tonumber(box), tonumber(item)
        local bad = {}
        local here = holds_within(t, function()
            local object = obj(item)
            local parent = object and object:parent()
            return parent ~= nil and parent:id() == box
        end, 30, "the box's " .. ITEM .. " here")
        expect(t, bad, here, "the " .. ITEM .. " is in our box at the host's id", tostring(item))
        peer_report("ready", bad)

        peer_wait_phase(t, "first")
        bad = {}
        expect(t, bad, arrives(t, item, KEY, "first"), "first: a plain write arrived", tostring((se_load_var(item, nil, KEY))))
        peer_report("first", bad)

        peer_wait_phase(t, "held")
        bad = {}
        expect(t, bad, stays_away(t, item, KEY, "held_1", ABSENT_SEC), "held: the held write did not arrive",
            tostring((se_load_var(item, nil, KEY))))
        expect(t, bad, se_load_var(item, nil, KEY) == "first", "held: the last voiced value stands",
            tostring((se_load_var(item, nil, KEY))))
        peer_report("held", bad)

        peer_wait_phase(t, "second")
        bad = {}
        expect(t, bad, arrives(t, item, KEY, "second"), "second: the next plain write arrived", tostring((se_load_var(item, nil, KEY))))
        peer_report("second", bad)

        peer_wait_phase(t, "rides")
        bad = {}
        expect(t, bad, arrives(t, item, OTHER_KEY, "other"), "rides: the other key's write arrived",
            tostring((se_load_var(item, nil, OTHER_KEY))))
        expect(t, bad, se_load_var(item, nil, KEY) == "held_2", "rides: the held value came with it",
            tostring((se_load_var(item, nil, KEY))))
        peer_report("rides", bad)
        t.wait(3)
    end,
}

-- Host + peer (-Peer): xrr_on_item_data_applied fires once per applied blob, with an se key and
-- a test-declared m_data key both readable inside it. box: one host write, one call on the peer;
-- reverse: the peer's write into the box is announced on the host, and the host handler's own
-- se_save_var never comes back; gift: calls after a give see both halves and stop; rejoin: the cut
-- carries the se half (the cut's m_data half and announcement are only logged), and one host
-- write after the rejoin is one call.
local PHASE  = "xrr_t_ida_phase"     -- host -> peer: "<name>|<payload>"
local RESULT = "xrr_t_ida_result"    -- peer -> host: "<name>|ok" or "<name>|<what failed>"
local CALLBACK    = "xrr_on_item_data_applied"
local SE_KEY      = "xrr_t_ida_se"
local PEER_KEY    = "xrr_t_ida_peer"
local CONTROL_KEY = "xrr_t_ida_control"
local HOST_ECHO, PEER_ECHO = "xrr_t_ida_echo_host", "xrr_t_ida_echo_peer"
local MD_KEY      = "xrr_t_ida_md"
local ITEM = "bandage"
local BOX  = "inventory_box"
local WANT = {
    box   = { se = "box",   md = 101 },
    gift  = { se = "gift",  md = 202 },
    away  = { se = "away",  md = 303 },
    after = { se = "after", md = 404 },
}

-- id -> { count, calls = { { se, md } } }, filled by this VM's handler.
local applied = {}

local function obj(id) return id and level.object_by_id(id) end

local function mdata_of(id)
    local tbl = alife_storage_manager.get_state()[MD_KEY]
    return tbl and tbl[id]
end

local function write_mdata(id, value)
    local state = alife_storage_manager.get_state()
    state[MD_KEY] = state[MD_KEY] or {}
    state[MD_KEY][id] = value
end

-- The built-in item_remaining_uses rider makes nearly every item blob fire the callback, so only
-- items carrying SE_KEY count. Runs inside the C++ apply: records, the role's coroutine judges.
local function on_item_data_applied(id)
    local se_value = se_load_var(id, nil, SE_KEY)
    if se_value == nil then return end
    local entry = applied[id]
    if not entry then
        entry = { count = 0, calls = {} }
        applied[id] = entry
    end
    entry.count = entry.count + 1
    entry.calls[entry.count] = { se = se_value, md = mdata_of(id) }
    se_save_var(id, nil, XrrHosting and HOST_ECHO or PEER_ECHO, entry.count)
end

local function applied_count(id) return applied[id] and applied[id].count or 0 end

local function hook()
    if _G.xrr_t_ida_unhook then _G.xrr_t_ida_unhook() end
    xrr_item_mdata.declare(MD_KEY)
    RegisterScriptCallback(CALLBACK, on_item_data_applied)
    _G.xrr_t_ida_unhook = function()
        UnregisterScriptCallback(CALLBACK, on_item_data_applied)
        local manifest = xrr_item_mdata.manifest
        for i = #manifest, 1, -1 do
            if manifest[i].key == MD_KEY then table.remove(manifest, i) end
        end
        alife_storage_manager.get_state()[MD_KEY] = nil
        _G.xrr_t_ida_unhook = nil
    end
end

local function unhook()
    if _G.xrr_t_ida_unhook then _G.xrr_t_ida_unhook() end
end

-- At load: a rejoined peer's role function starts after its join cut has landed.
if level.present() then hook() end

local function parent_of(id)
    local se = id and alife_object(id)
    return se and se.parent_id
end

local function held_by_actor(id)
    local object = obj(id)
    local parent = object and object:parent()
    return parent ~= nil and parent:id() == db.actor:id()
end

local function peer_slot()
    local players = XrrPlayers()
    for i = 1, players:GetPeerCount() do
        if not players:IsPeerHostAt(i) then
            return players:GetPeerNicknameAt(i), players:GetPeerNetidAt(i), players:GetPeerLocalIdAt(i)
        end
    end
end

local function host_avatar()
    local players = XrrPlayers()
    for i = 1, players:GetPeerCount() do
        if players:IsPeerHostAt(i) then return players:GetPeerLocalIdAt(i) end
    end
end

-- Polls `cond` for up to `sec`: true once it holds.
local function holds_within(t, cond, sec, what)
    local from = time_global()
    local held = false
    t.wait_until(function()
        held = cond()
        return held or time_global() - from >= sec * 1000
    end, sec + 5, what)
    return held
end

-- The count of `id` stays put for `sec`: "<before> -> <after>".
local function count_settles(t, id, sec)
    local before = applied_count(id)
    t.wait(sec)
    return applied_count(id) == before, before .. " -> " .. applied_count(id)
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

-- One frame for both halves, so one dirty mark: the se_save_var voices what m_data already holds.
local function host_write(id, want)
    write_mdata(id, want.md)
    se_save_var(id, nil, SE_KEY, want.se)
end

-- Peer

local function current_phase()
    return XrrPlayers():GetPeerVar(PHASE):match("^([^|]*)|")
end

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

-- Every call after `from` saw both halves the host wrote.
local function calls_match(id, from, want)
    local entry = applied[id]
    if not entry then return false, "no call" end
    for i = from + 1, entry.count do
        local call = entry.calls[i]
        if call.se ~= want.se or call.md ~= want.md then
            return false, string.format("call %d: se=%s md=%s", i, tostring(call.se), tostring(call.md))
        end
    end
    return true, entry.count - from .. " call(s)"
end

-- One write, one callback: waits for it, then lets a second one show up if there is one.
local function expect_one_call(t, bad, id, baseline, want, label)
    holds_within(t, function() return applied_count(id) > baseline end, 15, label .. ": the callback")
    t.wait(3)
    local count = applied_count(id) - baseline
    expect(t, bad, count == 1, label .. ": one callback for one write", count .. " call(s)")
    local same, detail = calls_match(id, baseline, want)
    expect(t, bad, same, label .. ": both halves readable inside the handler", detail)
end

return {
    save         = "test_place",
    timeout      = 900,
    join_timeout = 300,
    reloads      = true,

    host = function(t)
        if not _G.xrr_t_ida_unhook then hook() end
        local players = XrrPlayers()
        local nick, netid, avatar
        local box, box_item, gift
        t.defer(function()
            for _, id in ipairs({ box_item, gift }) do
                local se = alife_object(id)
                if se and se:section_name() == ITEM then alife_release_id(id) end
            end
            if box and alife_object(box) and alife_object(box):section_name() == BOX then alife_release_id(box) end
            unhook()
            if nick then
                players:SetPeerVarOf(nick, PHASE, "")
                players:SetPeerVarOf(nick, RESULT, "")
            end
        end)
        t.wait_until(function()
            nick, netid, avatar = peer_slot()
            local object = obj(avatar)
            return object and t.flat_distance(object:position(), db.actor:position()) < 15
        end, 120, "the peer's avatar next to the host")
        t.clear_hostiles()
        t.wait_until(xrr_item_mdata_ready, 30, "this machine's ItemMData prime")
        host_phase(t, nick, "start")

        -- box
        local actor = db.actor
        local pos = actor:position()
        local box_se = alife_create(BOX, vector():set(pos.x + 1.5, pos.y, pos.z), actor:level_vertex_id(), actor:game_vertex_id())
        if not box_se then t.fail("box not created") end
        box = box_se.id
        local item_se = alife_create_item(ITEM, box_se)
        if not item_se then t.fail(ITEM .. " not created in the box") end
        box_item = item_se.id
        t.wait_until(function() return obj(box) and obj(box_item) end, 30, "the box and its " .. ITEM .. " online")
        host_phase(t, nick, "box_ready", box .. "," .. box_item)
        host_write(box_item, WANT.box)
        host_phase(t, nick, "box_check", tostring(box_item))

        -- reverse: a peer write into the host's box lands here; the host handler's echo must not
        -- go back, though a host write on a box item is voiced.
        local before = applied_count(box_item)
        host_phase(t, nick, "reverse", tostring(box_item))
        local arrived = holds_within(t, function() return se_load_var(box_item, nil, PEER_KEY) == "peer" end, 15,
            "the peer's write into the box")
        t.check(arrived, "reverse: the peer's write into the box reached the host", tostring((se_load_var(box_item, nil, PEER_KEY))))
        t.check(applied_count(box_item) == before + 1, "reverse: the host announced it once",
            applied_count(box_item) - before .. " call(s)")
        host_phase(t, nick, "reverse_after", tostring(box_item))

        -- gift
        local gift_se = alife_create_item(ITEM, actor)
        if not gift_se then t.fail(ITEM .. " not created") end
        gift = gift_se.id
        t.wait_until(function() return held_by_actor(gift) end, 10, "the gift in the host's inventory")
        host_write(gift, WANT.gift)
        t.wait(3)   -- the 1 s m_data poll of the host's own inventory voices it once more
        host_phase(t, nick, "gift_ready", tostring(gift))
        players:SendGiveItem(netid, gift)
        t.wait_until(function() return parent_of(gift) == avatar end, 15, "the gift in the avatar")
        host_phase(t, nick, "gift_check", tostring(gift), 60)
        -- The peer's ADD for the take carries its whole se_object, so the host may announce it.
        local settled, detail = count_settles(t, gift, 5)
        t.check(settled, "gift: the host's count stays put (no ping-pong)", detail)
        t.log("gift: the peer handler's key on the host: " .. tostring((se_load_var(gift, nil, PEER_ECHO))))

        -- control: a peer write outside the handler does travel.
        before = applied_count(gift)
        host_phase(t, nick, "control", tostring(gift))
        arrived = holds_within(t, function() return se_load_var(gift, nil, CONTROL_KEY) == "control" end, 20,
            "the peer's own write")
        t.check(arrived, "control: the peer's plain se_save_var reached the host", tostring((se_load_var(gift, nil, CONTROL_KEY))))
        t.check(applied_count(gift) > before, "control: the host announced the peer's blob", applied_count(gift) - before .. " call(s)")
        host_phase(t, nick, "control_after", tostring(gift))

        -- rejoin
        players:SetPeerVarOf(nick, RESULT, "")
        players:SetPeerVarOf(nick, PHASE, "leave|")
        t.wait_until(function() return players:GetPeerCount() == 0 end, 90, "the peer to leave")
        -- Before anything else: a fast rejoin must not read "leave" again.
        players:SetPeerVarOf(nick, PHASE, "wait|")
        host_write(box_item, WANT.away)
        t.wait(1)
        host_phase(t, nick, "cut", tostring(box_item), 400)
        host_write(box_item, WANT.after)
        host_phase(t, nick, "after", tostring(box_item))
    end,

    peer = function(t)
        if not _G.xrr_t_ida_unhook then hook() end
        t.defer(unhook)
        local players = XrrPlayers()
        local host_avatar_id = host_avatar()
        if host_avatar_id then t.cmd("xrr_goto " .. host_avatar_id) end
        t.wait_until(xrr_item_mdata_ready, 60, "this machine's ItemMData prime")
        t.wait_until(function()
            local name = current_phase()
            return name == "start" or name == "wait" or name == "cut"
        end, 180, "a phase from the host")

        if current_phase() == "start" then
            peer_report("start", {})

            -- box
            local ids = {}
            for digits in peer_wait_phase(t, "box_ready"):gmatch("%d+") do ids[#ids + 1] = tonumber(digits) end
            local box, box_item = ids[1], ids[2]
            local bad = {}
            local here = holds_within(t, function()
                local object = obj(box_item)
                local parent = object and object:parent()
                return parent ~= nil and parent:id() == box
            end, 30, "the box's " .. ITEM .. " here")
            expect(t, bad, here, "box: the " .. ITEM .. " is in our box at the host's id", tostring(box_item))
            local baseline = applied_count(box_item)
            peer_report("box_ready", bad)

            peer_wait_phase(t, "box_check")
            bad = {}
            expect_one_call(t, bad, box_item, baseline, WANT.box, "box")
            peer_report("box_check", bad)

            -- reverse: a container write is sent only from inside the chain window.
            peer_wait_phase(t, "reverse")
            XrrNet():SetPeerChainWindow(true)
            se_save_var(box_item, nil, PEER_KEY, "peer")
            XrrNet():SetPeerChainWindow(false)
            baseline = applied_count(box_item)
            peer_report("reverse", {})

            peer_wait_phase(t, "reverse_after")
            bad = {}
            local settled, detail = count_settles(t, box_item, 4)
            expect(t, bad, settled, "reverse: nothing came back for our write", detail)
            expect(t, bad, applied_count(box_item) == baseline, "reverse: no call since our write",
                applied_count(box_item) - baseline .. " call(s)")
            expect(t, bad, se_load_var(box_item, nil, HOST_ECHO) == nil, "reverse: the host handler's se_save_var stayed there",
                tostring((se_load_var(box_item, nil, HOST_ECHO))))
            peer_report("reverse_after", bad)

            -- gift
            local gift = tonumber(peer_wait_phase(t, "gift_ready"))
            baseline = applied_count(gift)
            t.log("gift: " .. baseline .. " call(s) before the give")
            peer_report("gift_ready", {})

            peer_wait_phase(t, "gift_check")
            bad = {}
            expect(t, bad, holds_within(t, function() return held_by_actor(gift) end, 20, "the gift here"),
                "gift: in our inventory", tostring(gift))
            local announced = holds_within(t, function() return applied_count(gift) > baseline end, 15, "the gift's callback")
            expect(t, bad, announced, "gift: announced after the give", applied_count(gift) - baseline .. " call(s)")
            t.wait(3)
            local same
            same, detail = calls_match(gift, baseline, WANT.gift)
            expect(t, bad, announced and same, "gift: both halves readable inside the handler", detail)
            settled, detail = count_settles(t, gift, 5)
            expect(t, bad, settled, "gift: the count stays put (no ping-pong)", detail)
            peer_report("gift_check", bad)

            peer_wait_phase(t, "control")
            se_save_var(gift, nil, CONTROL_KEY, "control")
            baseline = applied_count(gift)
            peer_report("control", {})

            peer_wait_phase(t, "control_after")
            bad = {}
            settled, detail = count_settles(t, gift, 4)
            expect(t, bad, settled and applied_count(gift) == baseline, "control: nothing came back for our own write",
                baseline .. ", then " .. detail)
            peer_report("control_after", bad)

            peer_wait_phase(t, "leave")
            t.log("leaving so the host can write the box while we are away")
            XrrNet():EndSession()
            t.cmd("disconnect")
            t.wait(1e6)   -- this VM dies; the runner reconnects from the menu
        end

        -- The second join.
        local box_item = tonumber(peer_wait_phase(t, "cut", 240))
        local bad = {}
        local present = holds_within(t, function() return obj(box_item) ~= nil end, 60, "the box's " .. ITEM .. " here")
        expect(t, bad, present, "cut: the box " .. ITEM .. " is here after the rejoin", tostring(box_item))
        t.wait(8)   -- the cut's deferred riders flush once the world settles
        expect(t, bad, se_load_var(box_item, nil, SE_KEY) == WANT.away.se, "cut: the se key written while we were away came with the join",
            tostring((se_load_var(box_item, nil, SE_KEY))))
        t.log(string.format("cut: m_data half %s (want %d), announced %d time(s) since this file loaded",
            tostring(mdata_of(box_item)), WANT.away.md, applied_count(box_item)))
        local baseline = applied_count(box_item)
        peer_report("cut", bad)

        peer_wait_phase(t, "after")
        bad = {}
        expect_one_call(t, bad, box_item, baseline, WANT.after, "after")
        peer_report("after", bad)
        -- The var must reach the host before this machine quits.
        t.wait(3)
    end,
}

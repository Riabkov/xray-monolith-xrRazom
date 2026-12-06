-- Host + peer (-Peer): a condition the host sets on fresh box loot the moment its own copy
-- exists, as GAMMA's itms_manager.ItemProcessor does, reaches the peer's copy even when the
-- ITEM_STATE lands while that copy's client spawn is still queued. The peer counts its
-- "queued for the client spawn" lines for these ids: zero means the race was not hit and
-- the pass proves nothing.
local PHASE  = "xrr_isb_phase"    -- host -> peer: "<name>|<payload>"
local RESULT = "xrr_isb_result"   -- peer -> host: "<name>|ok" or "<name>|<what failed>"
local HITS   = "xrr_isb_hits"     -- peer -> host: replays queued for these ids
local BOX    = "inventory_box"
local FALLBACK_SECTIONS = { "swiss_knife", "detector_simple" }
local ITEM_COUNT = 16
local TOL = 0.01

-- The window is open only while the peer's prefetch thread loads a model it has not
-- loaded yet, so GAMMA's armor parts, one per distinct visual, come first.
local function item_sections()
    local sections, visuals = {}, {}
    ini_sys:section_for_each(function(section)
        if #sections < ITEM_COUNT and section:find("^prt_o_") then
            local visual = ini_sys:r_string_ex(section, "visual")
            if visual and not visuals[visual] then
                visuals[visual] = true
                sections[#sections + 1] = section
            end
        end
    end)
    local i = 0
    while #sections < ITEM_COUNT do
        i = i + 1
        sections[#sections + 1] = FALLBACK_SECTIONS[(i - 1) % #FALLBACK_SECTIONS + 1]
    end
    return sections
end

local function obj(id) return id and level.object_by_id(id) end

local function holds_section(id, section)
    local se = id and alife_object(id)
    return se ~= nil and se:section_name() == section
end

local function near(first, second) return first ~= nil and second ~= nil and math.abs(first - second) <= TOL end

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

local function host_phase(t, nick, name, payload, timeout)
    local players = XrrPlayers()
    players:SetPeerVarOf(nick, RESULT, "")
    players:SetPeerVarOf(nick, PHASE, name .. "|" .. (payload or ""))
    t.wait_until(function()
        return players:GetPeerVarOf(nick, RESULT):find("^" .. name .. "|") ~= nil
    end, timeout or 120, "the peer's verdict on " .. name)
    local verdict = players:GetPeerVarOf(nick, RESULT)
    return t.check(verdict == name .. "|ok", "peer: " .. name, verdict)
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

local function queued_replays_in_log(t, wanted)
    flush()
    t.wait(1)
    local file = io.open(getFS():update_path("$logs$", "xray_" .. (os.getenv("USERNAME") or user_name()) .. ".log"), "r")
    if not file then return -1, 0 end
    local hits, total = 0, 0
    for line in file:lines() do
        local id = tonumber(line:match("ItemState id=(%d+) .*queued for the client spawn"))
        if id then
            total = total + 1
            if wanted[id] then hits = hits + 1 end
        end
    end
    file:close()
    return hits, total
end

return {
    save    = "test_place",
    timeout = 300,

    host = function(t)
        local players = XrrPlayers()
        local nick, avatar, box
        t.defer(function()
            if holds_section(box, BOX) then alife_release_id(box) end
            if nick then
                for _, key in ipairs({ PHASE, RESULT, HITS }) do players:SetPeerVarOf(nick, key, "") end
            end
        end)
        t.wait_until(function()
            nick, avatar = peer_nick_and_avatar()
            local object = obj(avatar)
            return object and t.flat_distance(object:position(), db.actor:position()) < 15
        end, 120, "the peer's avatar next to the host")
        t.clear_hostiles()

        local actor = db.actor
        local pos = actor:position()
        local box_se = alife_create(BOX, vector():set(pos.x + 1.5, pos.y, pos.z), actor:level_vertex_id(), actor:game_vertex_id())
        if not box_se then t.fail("box not created") end
        box = box_se.id
        t.wait_until(function() return obj(box) end, 30, "the box online here")
        if not host_phase(t, nick, "box", tostring(box)) then t.fail("the box never came online on the peer") end

        local want, pending = {}, {}
        local sections = item_sections()
        t.log("sections: " .. table.concat(sections, ","))
        for i, section in ipairs(sections) do
            local se = alife():create(section, pos, actor:level_vertex_id(), actor:game_vertex_id(), box)
            if not se then t.fail(section .. " not created") end
            want[se.id] = 0.1 + 0.05 * (i % 16)
            pending[se.id] = true
        end
        -- Set on the first tick each copy exists here, before the peer's copy can.
        t.wait_until(function()
            for id in pairs(pending) do
                local item = obj(id)
                if item then
                    item:set_condition(want[id])
                    pending[id] = nil
                end
            end
            return next(pending) == nil
        end, 30, "the box's items online here")

        local listed = {}
        for id, condition in pairs(want) do listed[#listed + 1] = id .. "=" .. condition end
        host_phase(t, nick, "check", table.concat(listed, ","), 120)
        local hits_str = players:GetPeerVarOf(nick, HITS)
        local hits, total = hits_str:match("^(-?%d+)/(%d+)$")
        t.log("replays queued on the peer for these ids: " .. hits_str)
        if tonumber(hits) == 0 then
            if tonumber(total) >= 40 then
                t.log("queued-state log budget (40) was already spent — hit count unknown")
            else
                t.log("the race was not hit — this pass does not exercise the replay")
            end
        end
    end,

    peer = function(t)
        local players = XrrPlayers()
        local host_avatar_id
        t.wait_until(function()
            host_avatar_id = host_avatar()
            return host_avatar_id ~= nil
        end, 30, "the host's avatar listed here")
        t.cmd("xrr_goto " .. host_avatar_id)

        local box = tonumber(peer_wait_phase(t, "box"))
        t.wait_until(function() return obj(box) end, 60, "the box online here")
        peer_report("box", {})

        local want = {}
        for id, condition in peer_wait_phase(t, "check"):gmatch("(%d+)=([%d%.]+)") do
            want[tonumber(id)] = tonumber(condition)
        end
        t.wait_until(function()
            for id in pairs(want) do if not obj(id) then return false end end
            return true
        end, 60, "the box's items online here")
        t.wait(3)   -- queued replays drain, binders run their first updates

        local bad = {}
        for id, condition in pairs(want) do
            local got = obj(id):condition()
            if not near(got, condition) then
                bad[#bad + 1] = string.format("%s(%d) %.2f want %.2f", obj(id):section(), id, got, condition)
            end
        end
        local hits, total = queued_replays_in_log(t, want)
        t.log(string.format("replays queued for these ids: %d (total logged: %d)", hits, total))
        players:SetPeerVar(HITS, hits .. "/" .. total)
        t.check(#bad == 0, "the host's conditions on the peer's copies", table.concat(bad, "; "))
        peer_report("check", bad)
        t.wait(2)
    end,
}

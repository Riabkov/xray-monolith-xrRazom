-- Host + peer: the peer's park for a ground ITEM_SPAWN, held open by xrr_test_claim_hold
-- on the bolt_bullet section. Run with -Peer. A bolt is never saved, so the creation rows
-- skip it and its online edge sends a ground ITEM_SPAWN (xrr_on_world_item_online).
--   land    the parked spawn lands at the host's id once the hold clears, not before, and
--           carries the condition an ITEM_STATE set while it was parked, the se_object var
--           saved before its online edge (no ITEM_STATE refused for it) and the one saved
--           while it was parked; no section-mismatch link line was logged for it
--   offline the host lets the landed bolt switch offline, switches it offline and saves an se_object var: the
--           peer's copy stays and takes the var while the host still holds it offline,
--           and keeps it across the host's next online edge
--   remove  an ITEM_REMOVE while parked ends the park: the bolt never lands
local PHASE  = "xrr_gsp_phase"    -- host -> peer: "<name>|<payload>"
local RESULT = "xrr_gsp_result"   -- peer -> host: "<name>|ok" or "<name>|fail"
local BOLT = "bolt_bullet"        -- not "bolt": every NPC mirror brings one, and those would park too
local CONDITION = 0.37
local SE_BEFORE, SE_PARKED, SE_OFFLINE = "xrr_gsp_before", "xrr_gsp_parked", "xrr_gsp_offline"   -- se_object var names
local ABSENT_MS = 3000

local function obj(id) return id and level.object_by_id(id) end

local function bolt_here(id)
    local object = obj(id)
    local se = id and alife_object(id)
    return (object ~= nil and object:section() == BOLT) or (se ~= nil and se:section_name() == BOLT)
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

-- flush() only asks the logger thread; the wait lets it write before the read.
local function log_lines(t)
    flush()
    t.wait(1)
    local file = io.open(getFS():update_path("$logs$", "xray_" .. (os.getenv("USERNAME") or user_name()) .. ".log"), "r")
    if not file then return {} end
    local out = {}
    for line in file:lines() do out[#out + 1] = line end
    file:close()
    return out
end

-- One launch log spans the suite and ids recycle, so only lines after `from` count.
local function logged_since(lines, from, ...)
    local needles = { ... }
    for i = from + 1, #lines do
        local hit = true
        for _, needle in ipairs(needles) do
            if not lines[i]:find(needle, 1, true) then hit = false break end
        end
        if hit then return true end
    end
    return false
end

local function wait_logged(t, from, sec, what, ...)
    local deadline = time_global() + sec * 1000
    while not logged_since(log_lines(t), from, ...) do
        if time_global() > deadline then t.fail("no log line: " .. what) end
    end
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

local function peer_report(name, ok)
    XrrPlayers():SetPeerVar(RESULT, name .. "|" .. (ok and "ok" or "fail"))
end

-- Every frame for `ms`: false if `present()` was ever true.
local function absent_for(t, ms, present, what)
    local from = time_global()
    local seen = false
    t.wait_until(function()
        if present() then seen = true end
        return time_global() - from >= ms
    end, 30, what)
    return not seen
end

return {
    save    = "test_place",
    timeout = 300,

    host = function(t)
        local players = XrrPlayers()
        local nick, avatar
        local bolts = {}
        t.defer(function()
            for _, id in ipairs(bolts) do
                if bolt_here(id) then
                    se_save_var(id, nil, SE_BEFORE, nil)
                    se_save_var(id, nil, SE_PARKED, nil)
                    se_save_var(id, nil, SE_OFFLINE, nil)
                    alife_release_id(id)
                end
            end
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

        local actor = db.actor
        -- se_before: an se_object var saved while the bolt is held offline past the
        -- resync's 100 ms delay, so its ITEM_STATE would go out ahead of the ITEM_SPAWN.
        local function drop_bolt(se_before)
            local lvid = level.vertex_in_direction(actor:level_vertex_id(), actor:direction(), 2)
            local se = alife():create(BOLT, level.vertex_position(lvid), lvid, actor:game_vertex_id())
            if not se then t.fail(BOLT .. " not created") end
            bolts[#bolts + 1] = se.id
            if se_before then
                alife():set_switch_online(se.id, false)
                se_save_var(se.id, nil, SE_BEFORE, se_before)
                t.wait(1)
                t.check(obj(se.id) == nil, "host: the bolt stayed offline over the se_save_var")
                alife():set_switch_online(se.id, true)
            end
            t.wait_until(function() return obj(se.id) ~= nil end, 15, "the bolt online here")
            return se.id
        end

        -- land: the spawn went out at the bolt's online edge, the state follows it.
        host_phase(t, nick, "hold")
        local bolt = drop_bolt("before")
        t.wait(1)
        t.check(XrrAlife():SetItemCondition(bolt, CONDITION), "host: SetItemCondition took the bolt")
        t.check(math.abs(obj(bolt):condition() - CONDITION) < 0.01, "host: the bolt's own condition",
            tostring(obj(bolt):condition()))
        se_save_var(bolt, nil, SE_PARKED, "parked")
        host_phase(t, nick, "land", tostring(bolt), 90)

        -- offline: the landed bolt was announced, so its state goes out with no client object here.
        -- A bolt's record clears flSwitchOffline (CSE_ALifeItemBolt), so without this it never switches offline.
        alife():set_switch_offline(bolt, true)
        alife():set_switch_online(bolt, false)
        t.wait_until(function() return obj(bolt) == nil end, 30, "the bolt offline here")
        se_save_var(bolt, nil, SE_OFFLINE, "offline")
        host_phase(t, nick, "offline", tostring(bolt), 60)
        t.check(obj(bolt) == nil, "host: the bolt stayed offline through the peer's check")
        alife():set_switch_online(bolt, true)
        t.wait_until(function() return obj(bolt) ~= nil end, 30, "the bolt online again here")
        host_phase(t, nick, "online", tostring(bolt), 60)

        -- remove
        host_phase(t, nick, "hold")
        local doomed = drop_bolt()
        t.wait(1)
        alife_release_id(doomed)
        t.wait_until(function() return obj(doomed) == nil and alife_object(doomed) == nil end, 10, "the bolt released here")
        host_phase(t, nick, "remove", tostring(doomed), 90)
    end,

    peer = function(t)
        t.defer(function() t.cmd("xrr_test_claim_hold off") end)
        local host_avatar_id = host_avatar()
        t.check(host_avatar_id ~= nil, "host avatar found", tostring(host_avatar_id))
        t.cmd("xrr_goto " .. host_avatar_id)

        local mark = 0
        local function hold()
            peer_wait_phase(t, "hold")
            mark = #log_lines(t)
            t.cmd("xrr_test_claim_hold " .. BOLT)
            wait_logged(t, mark, 5, "the claim hold (is the hook registered?)", "[xrRazom][test] claim hold on " .. BOLT)
            peer_report("hold", true)
        end
        local function parked_line(id)
            return "ItemSpawn: id=" .. id .. " sec=" .. BOLT .. " on the ground", "parked"
        end

        hold()
        do
            local bolt = tonumber(peer_wait_phase(t, "land"))
            wait_logged(t, mark, 10, "the parked spawn", parked_line(bolt))
            local ok = t.check(absent_for(t, ABSENT_MS, function() return bolt_here(bolt) end, "the held spawn"),
                "land: no copy while held")
            t.log("land: state merged line " .. tostring(logged_since(log_lines(t), mark,
                "ItemState id=" .. bolt .. " ", "merged into a parked spawn")))
            t.cmd("xrr_test_claim_hold off")
            t.wait_until(function() return obj(bolt) ~= nil end, 15, "the bolt landed")
            local copy = obj(bolt)
            ok = t.check(copy:section() == BOLT and copy:parent() == nil, "land: the copy is on the ground at the host's id",
                copy:section()) and ok
            ok = t.check(math.abs(copy:condition() - CONDITION) < 0.01, "land: the parked state is on the landed copy",
                tostring(copy:condition())) and ok
            t.wait_until(function() return se_load_var(bolt, nil, SE_PARKED) == "parked" end, 10,
                "the parked se_object var on the landed copy")
            ok = t.check(se_load_var(bolt, nil, SE_BEFORE) == "before", "land: the pre-online se_object var landed",
                tostring((se_load_var(bolt, nil, SE_BEFORE)))) and ok
            local lines = log_lines(t)
            ok = t.check(not logged_since(lines, mark, "ItemState id=" .. bolt .. " ", "-> refused"),
                "land: no ItemState for the bolt was refused") and ok
            -- The hold leaves no occupant at the id, so this only guards the retry's link.
            ok = t.check(not logged_since(lines, mark, "WorldItem link: section mismatch id=" .. bolt .. " local="),
                "land: no section-mismatch link line for the bolt") and ok
            peer_report("land", ok)
        end

        do
            local bolt = tonumber(peer_wait_phase(t, "offline"))
            local kept = true
            t.wait_until(function()
                if not bolt_here(bolt) then kept = false end
                return se_load_var(bolt, nil, SE_OFFLINE) == "offline"
            end, 15, "the se_object var the host saved while holding the bolt offline")
            local ok = t.check(kept and obj(bolt) ~= nil, "offline: the copy stayed while the host held the bolt offline")
            ok = t.check(not logged_since(log_lines(t), mark, "ItemState id=" .. bolt .. " ", "-> refused"),
                "offline: no ItemState for the bolt was refused") and ok
            peer_report("offline", ok)
        end
        do
            local bolt = tonumber(peer_wait_phase(t, "online"))
            -- The host's online edge sends the bolt's spawn again, ahead of this phase.
            t.wait(2)
            local copy = obj(bolt)
            local ok = t.check(copy ~= nil and copy:section() == BOLT and copy:parent() == nil,
                "online: the copy is still on the ground at the host's id")
            ok = t.check(se_load_var(bolt, nil, SE_OFFLINE) == "offline", "online: the var survived the online edge",
                tostring((se_load_var(bolt, nil, SE_OFFLINE)))) and ok
            ok = t.check(not logged_since(log_lines(t), mark, "ItemState id=" .. bolt .. " ", "-> refused"),
                "online: no ItemState for the bolt was refused") and ok
            peer_report("online", ok)
        end

        hold()
        do
            local doomed = tonumber(peer_wait_phase(t, "remove"))
            wait_logged(t, mark, 10, "the parked spawn", parked_line(doomed))
            t.wait(2)
            t.cmd("xrr_test_claim_hold off")
            local ok = t.check(absent_for(t, ABSENT_MS, function() return bolt_here(doomed) end, "the removed spawn"),
                "remove: the removed bolt never landed")
            peer_report("remove", ok)
        end
        t.wait(3)
    end,
}

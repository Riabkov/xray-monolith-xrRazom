-- Host + peer: a second and a third session in one process. The peer leaves and joins
-- again; then the host ends its session, loads a save (hosting re-arms only at a new
-- actor spawn), hosts again and the peer joins a third time. Each join must complete
-- like the first, and what a bind shows of the session (flags, roster, peer vars, the
-- joined tip, the peer's entry phases) must be fresh on both sides.
-- Each role tells its entries apart by its own marker lines: the log is per launch.
local STAGE   = "xrr_t_re_stage"     -- host -> peer: "leave" now, "end" about to end
local PROBE   = "xrr_t_re_probe"     -- host -> peer: "1", erased while the peer is away
local DONE    = "xrr_t_re_done"      -- peer -> host: "<join>:ok" or "<join>:fail"
local SCRATCH = "xrr_t_re_scratch"   -- host-local session scratch
local SAVE    = "xrr_test_reentry"

local ENDING  = "[xrr_test][host] session_reentry: ending the session"
local LEFT    = "[xrr_test][peer] session_reentry: leaving"
local PARKED  = "[xrr_test][peer] session_reentry: parked for the host's end"

local MALFORMED = "[xrRazom][RPC] Malformed message"
local DRAIN     = "[xrRazom] Peer disconnected: netid="
local SESSION_IDLE = "-> Idle (session end)"
local LIVE         = "-> Live (world ready)"

local function obj(id) return id and level.object_by_id(id) end

-- Hooked when the file loads, ahead of the join's CLIENT_READY in every entry.
local tips = {}
if level.present() and news_manager then
    local orig_tip = news_manager.send_tip
    news_manager.send_tip = function(actor, text, ...)
        tips[#tips + 1] = text
        return orig_tip(actor, text, ...)
    end
end

local function joined_tips(nick, from)
    local joined, count = string.format(game.translate_string("ui_xrr_join_joined"), nick), 0
    for i = from + 1, #tips do
        if tips[i] == joined then count = count + 1 end
    end
    return count
end

-- flush() only asks the logger thread; the wait lets it write before the read. The
-- file is named for the Windows user at startup; user_name() can change later.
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

local function last_index(lines, needle)
    for i = #lines, 1, -1 do
        if lines[i]:find(needle, 1, true) then return i end
    end
end

local function count_after(lines, from, needle, also)
    local count = 0
    for i = (from or 0) + 1, #lines do
        if lines[i]:find(needle, 1, true) and (not also or lines[i]:find(also, 1, true)) then count = count + 1 end
    end
    return count
end

-- Logged, not asserted: some are routine; the counts are the before/after data.
local function log_stale_id_counts(t, lines, from)
    t.log(string.format("stale-id lines since the join: possess=%d rows=%d worldseed_dropping=%d",
                        count_after(lines, from, "![xrRazom][possess]"),
                        count_after(lines, from, "![xrRazom][rows]"),
                        count_after(lines, from, "[xrRazom][worldseed] dropping")))
end

local function eventually(t, pred, sec)
    for _ = 1, sec * 2 do
        if pred() then return true end
        t.wait(0.5)
    end
    return pred()
end

local function peer_nick_and_avatar()
    local players = XrrPlayers()
    for i = 1, players:GetPeerCount() do
        if not players:IsPeerHostAt(i) then
            return players:GetPeerNicknameAt(i), players:GetPeerLocalIdAt(i)
        end
    end
end

-- Every name set and none twice; returns how many entries are the host's avatar.
local function roster_checks(t, label)
    local players = XrrPlayers()
    t.check(eventually(t, function()
        for i = 1, players:GetPeerCount() do
            if players:GetPeerNicknameAt(i) == "" then return false end
        end
        return true
    end, 30), label .. ": every roster name set")
    local seen, dup, hosts = {}, nil, 0
    for i = 1, players:GetPeerCount() do
        local name = players:GetPeerNicknameAt(i)
        if seen[name] then dup = name end
        seen[name] = true
        if players:IsPeerHostAt(i) then hosts = hosts + 1 end
    end
    t.check(dup == nil, label .. ": no player twice in the roster", dup)
    t.check(eventually(t, function() return XrrPeerCount == players:GetPeerCount() end, 5),
            label .. ": XrrPeerCount matches the roster", tostring(XrrPeerCount) .. " vs " .. players:GetPeerCount())
    return hosts
end

-- from: the log line the join's window starts at; tip_from: the tips seen before it.
local function host_join_checks(t, label, nick, from, tip_from)
    local players = XrrPlayers()
    t.check(XrrHosting == true and XrrSessionActive == true,
            label .. ": hosting", string.format("XrrHosting=%s XrrSessionActive=%s",
            tostring(XrrHosting), tostring(XrrSessionActive)))
    roster_checks(t, label)
    local entries = 0
    for i = 1, players:GetPeerCount() do
        if players:GetPeerNicknameAt(i) == nick then entries = entries + 1 end
    end
    t.check(entries == 1, label .. ": the peer once in the roster", entries .. " entries")
    t.check(eventually(t, function() return joined_tips(nick, tip_from) >= 1 end, 20), label .. ": a joined tip")
    t.wait(2)
    t.check(joined_tips(nick, tip_from) == 1, label .. ": exactly one joined tip", joined_tips(nick, tip_from) .. " shown")
    local lines = log_lines(t)
    local hello = count_after(lines, from, "HELLO accepted: peer_id=", " nick=" .. nick .. " ")
    t.check(hello == 1, label .. ": one HELLO accepted for the peer", hello .. " lines")
    t.check(count_after(lines, from, "HELLO from already-known peer") == 0, label .. ": no HELLO taken for a known peer")
    local bad = count_after(lines, from, MALFORMED)
    t.check(bad == 0, label .. ": no malformed message on the host", bad .. " lines")
    log_stale_id_counts(t, lines, from)
end

-- The peer's join window starts at its last session end.
local function peer_join_checks(t, label)
    local players = XrrPlayers()
    local ok = t.check(XrrNet():IsConnected() and XrrSessionActive == true and XrrHosting == false,
                       label .. ": a client session", string.format("connected=%s XrrSessionActive=%s XrrHosting=%s",
                       tostring(XrrNet():IsConnected()), tostring(XrrSessionActive), tostring(XrrHosting)))
    -- Logged only: IsPeerHostAt on a peer leans on the join bulk's source, no test asserts it.
    t.log(label .. ": " .. roster_checks(t, label) .. " roster entries marked as the host")
    local lines = log_lines(t)
    local from = last_index(lines, SESSION_IDLE)
    ok = t.check(from ~= nil, label .. ": the last session end is in the log") and ok
    ok = t.check(count_after(lines, from, LIVE) >= 1, label .. ": the join reached Live",
                 count_after(lines, from, "[xrRazom][phase] entry ") .. " entry phase lines") and ok
    for i = (from or 0) + 1, #lines do
        if lines[i]:find("[xrRazom][phase] entry ", 1, true) then t.log("phase: " .. lines[i]) end
    end
    local bad = count_after(lines, from, MALFORMED)
    ok = t.check(bad == 0, label .. ": no malformed message on the peer", bad .. " lines") and ok
    log_stale_id_counts(t, lines, from)
    if XrrNet():PendingError() ~= "" then t.log("pending error carried in: " .. XrrNet():PendingError()) end
    return ok
end

local function leave(t)
    t.log("session_reentry: leaving")
    XrrNet():EndSession()
    t.cmd("disconnect")
    t.wait(1e6)   -- this VM dies; the runner reconnects from the menu
end

local function host_second_join(t, players, nick)
    local before = players:GetPeerCount()
    players:SetPeerVar(SCRATCH, "1")
    t.defer(function()
        players:SetPeerVar(SCRATCH, "")
        if XrrHosting then
            for _, key in ipairs({ STAGE, PROBE, DONE }) do players:SetPeerVarOf(nick, key, "") end
        end
    end)

    local mark, tip_mark = #log_lines(t), #tips
    players:SetPeerVarOf(nick, PROBE, "1")
    players:SetPeerVarOf(nick, STAGE, "leave")
    t.wait_until(function() return players:GetPeerCount() == 0 end, 90, "the peer to leave")
    -- Stored, not pushed: the restore push of the next join must not carry them.
    players:SetPeerVarOf(nick, STAGE, "")
    players:SetPeerVarOf(nick, PROBE, "")
    t.check(XrrHosting == true, "still hosting after the peer left")
    t.check(eventually(t, function() return XrrPeerCount == 0 end, 5), "XrrPeerCount 0 after the leave",
            tostring(XrrPeerCount))

    local avatar
    t.wait_until(function()
        local found_nick
        found_nick, avatar = peer_nick_and_avatar()
        return found_nick == nick and obj(avatar)
    end, 300, "the peer to join again")
    t.check(players:GetPeerCount() == before, "the roster is back to its size", players:GetPeerCount() .. " vs " .. before)
    host_join_checks(t, "second join", nick, mark, tip_mark)
    local lines = log_lines(t)
    local drained = last_index(lines, DRAIN)
    local hello = last_index(lines, "HELLO accepted: peer_id=")
    t.check(count_after(lines, mark, DRAIN) == 1, "the leaver's disconnect drained once",
            count_after(lines, mark, DRAIN) .. " lines")
    local drain_first = drained ~= nil and hello ~= nil and drained < hello
    t.check(drain_first, "the leaver's disconnect drained before the second HELLO",
            tostring(drained) .. " vs " .. tostring(hello))
    if drain_first then
        local failed, unreg = 0, 0
        for i = drained + 1, hello - 1 do
            if lines[i]:find("RELIABLE SEND FAILED", 1, true) then failed = failed + 1 end
            if lines[i]:find("(unregistered)", 1, true) then unreg = unreg + 1 end
        end
        t.check(failed == 0, "nothing sent to the closed connection", failed .. " failures")
        t.check(unreg == 0, "the closed connection not drained twice", unreg .. " lines")
    end

    t.wait_until(function() return players:GetPeerVarOf(nick, DONE):find("^second:") ~= nil end, 180,
                 "the peer's second-join verdict")
    t.check(players:GetPeerVarOf(nick, DONE) == "second:ok", "peer: the second join is fresh", players:GetPeerVarOf(nick, DONE))
end

local function host_end_and_reload(t, players, nick)
    players:SetPeerVarOf(nick, DONE, "")
    players:SetPeerVarOf(nick, STAGE, "end")
    t.wait(3)   -- the peer parks before the end clears its vars
    t.cmd("save " .. SAVE)
    t.check(players:GetPeerVar(SCRATCH) == "1", "host scratch var set before the end")
    t.log("session_reentry: ending the session")
    XrrNet():EndSession()
    t.check(XrrHosting == false and XrrSessionActive == false, "the host's session ended",
            string.format("XrrHosting=%s XrrSessionActive=%s",
                          tostring(XrrHosting), tostring(XrrSessionActive)))
    t.check(players:GetPeerCount() == 0 and XrrPeerCount == 0, "no peers after the end",
            players:GetPeerCount() .. " / " .. tostring(XrrPeerCount))
    t.check(players:GetPeerVar(SCRATCH) == "", "the session end cleared the host's scratch var", players:GetPeerVar(SCRATCH))
    t.wait(5)   -- as host_ends and the world load after it
    for _ = 1, 3 do
        t.cmd("load " .. SAVE)
        t.wait(5)   -- this VM dies with the load
    end
    t.fail("the load of " .. SAVE .. " never started")
end

local function host_third_join(t, players, nick, lines)
    t.defer(function()
        for _, key in ipairs({ STAGE, PROBE, DONE }) do players:SetPeerVarOf(nick, key, "") end
    end)
    local from = last_index(lines, "end_session: is_host=1")
    t.check(from ~= nil, "the host's session end is in the log")
    t.check(players:GetPeerVar(SCRATCH) == "", "the new session starts with no host scratch var", players:GetPeerVar(SCRATCH))
    host_join_checks(t, "third join", nick, from, 0)
    t.wait_until(function() return players:GetPeerVarOf(nick, DONE):find("^third:") ~= nil end, 180,
                 "the peer's third-join verdict")
    t.check(players:GetPeerVarOf(nick, DONE) == "third:ok", "peer: the third join is fresh", players:GetPeerVarOf(nick, DONE))
end

return {
    save         = "29",
    timeout      = 600,
    join_timeout = 400,
    reloads      = true,

    host = function(t)
        local players = XrrPlayers()
        local nick, avatar
        t.wait_until(function()
            nick, avatar = peer_nick_and_avatar()
            return nick and nick ~= "" and obj(avatar)
        end, 120, "the peer's avatar")
        local lines = log_lines(t)
        if last_index(lines, ENDING) then return host_third_join(t, players, nick, lines) end
        host_second_join(t, players, nick)
        host_end_and_reload(t, players, nick)
    end,

    peer = function(t)
        local players = XrrPlayers()
        local lines = log_lines(t)
        if last_index(lines, PARKED) then
            local ok = peer_join_checks(t, "third join")
            players:SetPeerVar(DONE, "third:" .. (ok and "ok" or "fail"))
            t.wait(3)
            return
        end
        if not last_index(lines, LEFT) then
            t.wait_until(function() return players:GetPeerVar(STAGE) == "leave" end, 120, "the host's go to leave")
            t.check(players:GetPeerVar(PROBE) == "1", "the host's probe var arrived before the leave", players:GetPeerVar(PROBE))
            leave(t)
        end

        local ok = peer_join_checks(t, "second join")
        ok = t.check(players:GetPeerVar(PROBE) == "", "a var the host erased while we were away is gone",
                     players:GetPeerVar(PROBE)) and ok
        players:SetPeerVar(DONE, "second:" .. (ok and "ok" or "fail"))
        t.wait_until(function() return players:GetPeerVar(STAGE) == "end" end, 180, "the host's session end")
        t.log("session_reentry: parked for the host's end")
        t.wait(1e6)   -- the reset disconnects this world; the runner reconnects from the menu
    end,
}

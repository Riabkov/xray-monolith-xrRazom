-- Host + peer: the peer leaves with a bare "disconnect" and no EndSession, as GAMMA's
-- BusyHands "Return to Main Menu" does. The unload must end its session: the host sees
-- the peer go, and the peer, back at the menu, rejoins through the runner.
local PHASE  = "xrr_test_phase"    -- host -> peer: leave, back
local RESULT = "xrr_test_result"   -- peer -> host: ok / fail
local ENDED  = "peer world unloading outside a co-op transition"
local LEAVING = "leaving with a bare disconnect"

local function peer_nick()
    local players = XrrPlayers()
    for i = 1, players:GetPeerCount() do
        if not players:IsPeerHostAt(i) then return players:GetPeerNicknameAt(i) end
    end
end

-- Only after the last `mark`: an earlier test in the same launch may have logged `needle`.
-- flush() only asks the logger thread; the wait lets it write before the read.
local function log_has_after(t, mark, needle)
    flush()
    t.wait(1)
    local file = io.open(getFS():update_path("$logs$", "xray_" .. (os.getenv("USERNAME") or user_name()) .. ".log"), "r")
    if not file then return false end
    local marked, found = false, false
    for line in file:lines() do
        if line:find(mark, 1, true) then
            marked, found = true, false
        elseif marked and line:find(needle, 1, true) then
            found = true
        end
    end
    file:close()
    return found
end

return {
    save         = "test_place",
    timeout      = 420,
    reloads      = true,

    host = function(t)
        local players = XrrPlayers()
        local nick
        t.wait_until(function() nick = peer_nick() return nick and nick ~= "" end, 90, "the peer")

        players:SetPeerVarOf(nick, PHASE, "leave")
        -- With the session left half-open the peer never leaves: the link stays up.
        t.wait_until(function() return players:GetPeerCount() == 0 end, 30, "the peer to leave")
        players:SetPeerVarOf(nick, PHASE, "back")
        t.check(true, "a bare disconnect took the peer out of the session")

        t.wait_until(function() return players:GetPeerCount() >= 1 end, 240, "the peer to rejoin")
        t.wait_until(function() return players:GetPeerVarOf(nick, RESULT) ~= "" end, 120, "the peer's verdict")
        t.check(players:GetPeerVarOf(nick, RESULT) == "ok", "the peer logged the session end at its unload",
            players:GetPeerVarOf(nick, RESULT))

        for _, key in ipairs({ PHASE, RESULT }) do players:SetPeerVarOf(nick, key, "") end
    end,

    peer = function(t)
        local players = XrrPlayers()
        t.wait_until(function() return players:GetPeerVar(PHASE) ~= "" end, 90, "a phase from the host")
        if players:GetPeerVar(PHASE) == "leave" then
            t.log(LEAVING)
            t.cmd("disconnect")
            t.wait(1e6)   -- this VM dies; the runner reconnects from the menu
        end

        t.wait_until(function() return players:GetPeerVar(PHASE) == "back" end, 120, "the host's go")
        local ok = t.check(log_has_after(t, LEAVING, ENDED), "the unload ended the session", ENDED)
        players:SetPeerVar(RESULT, ok and "ok" or "fail")
        -- The var must reach the host before this machine quits.
        t.wait(3)
    end,
}

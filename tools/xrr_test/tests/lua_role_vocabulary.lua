-- Host + peer, the last test of its world (the peer ends its own session): the session
-- predicates Lua sees, against their expected value in each situation a scripted run
-- reaches. H0 hosting with no peer (solo, then again after the peer left), H+ hosting
-- with the peer, P the peer, R the peer after its session ended with its world still
-- loaded, O2 the same with the orphan latch its link loss would set.
local GO = "xrr_t_vocab_go"   -- host -> peer: "1" once the host has checked H+

local OLD_NAMES = {
    { "XrrIsConnected()", function() return XrrIsConnected() end },
    { "XrrIsHosted()",    function() return XrrIsHosted() end },
    { "XrrIsHost()",      function() return XrrIsHost() end },
    { "XrrIsClient()",    function() return XrrIsClient() end },
    { "XrrWillHost()",    function() return XrrWillHost() end },
    { "XrrSessionActive", function() return XrrSessionActive end },
    { "XrrHosting",       function() return XrrHosting end },
    { "XrrPeerCount > 0", function() return XrrPeerCount > 0 end },
}

local function host_session_setting()
    return get_console():get_bool("xrr_host_session")
end

-- In OLD_NAMES order.
local function expected_old(situation)
    local setting = host_session_setting()
    local rows = {
        H0 = { false, true,  true,  false, true,    true,  true,  false },
        Hp = { false, true,  true,  false, true,    true,  true,  true  },
        P  = { true,  false, false, true,  false,   true,  false, true  },
        R  = { false, false, true,  false, setting, false, false, false },
        O2 = { false, false, false, true,  setting, false, false, false },
    }
    return rows[situation]
end

local function check_situation(t, situation, label)
    local expected = expected_old(situation)
    for i, row in ipairs(OLD_NAMES) do
        local ok, actual = pcall(row[2])
        t.check(ok and actual == expected[i], label .. ": " .. row[1] .. " is " .. tostring(expected[i]),
                ok and tostring(actual) or ("error " .. tostring(actual)))
    end
end

local function guest_nick()
    local players = XrrPlayers()
    for i = 1, players:GetPeerCount() do
        if not players:IsPeerHostAt(i) then return players:GetPeerNicknameAt(i) end
    end
end

return {
    save    = "29",
    timeout = 180,

    solo = function(t)
        t.wait_until(function() return XrrHosting == true end, 60, "the host's socket to open")
        check_situation(t, "H0", "host before the peer")
    end,

    host = function(t)
        local players = XrrPlayers()
        local nick = guest_nick()
        if not nick or nick == "" then t.fail("no peer") end
        t.defer(function() players:SetPeerVarOf(nick, GO, "") end)
        t.wait_until(function() return XrrPeerCount > 0 end, 30, "the peer's avatar counted")
        check_situation(t, "Hp", "host with the peer")
        players:SetPeerVarOf(nick, GO, "1")
        t.peers_done()
        t.wait_until(function() return XrrPeerCount == 0 end, 30, "the peer's avatar gone")
        check_situation(t, "H0", "host after the peer left")
    end,

    peer = function(t)
        local players = XrrPlayers()
        t.wait_until(function() return XrrPeerCount > 0 end, 30, "the host's avatar counted")
        check_situation(t, "P", "peer in session")
        t.wait_until(function() return players:GetPeerVar(GO) == "1" end, 60, "the host's go")
        XrrNet():EndSession()
        check_situation(t, "R", "peer after its session ended")
        _G.XrrPeerWorldOrphaned = true
        check_situation(t, "O2", "peer orphaned")
    end,
}

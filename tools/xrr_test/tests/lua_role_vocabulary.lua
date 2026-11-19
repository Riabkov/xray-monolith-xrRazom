-- Host + peer, the last test of its world (the peer ends its own session): the session
-- predicates Lua sees, against their expected value in each situation a scripted run
-- reaches. H0 hosting with no peer (solo, then again after the peer left), H+ hosting
-- with the peer, P the peer, R the peer after its session ended with its world still
-- loaded, O2 the same with the orphan latch its link loss would set.
-- The old names' half passes on an exe without XrrPeering; the new names' half does not.
local GO = "xrr_t_vocab_go"   -- host -> peer: "1" once the host has checked H+
local VM_LOADED = "[xrRazom] xrr_core loaded"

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

local EXPECTED_PEERING = { H0 = false, Hp = false, P = true, R = true, O2 = true }

-- The aliases' bodies before they were aliases, read from the binds.
local function owned_world_old()
    if not (XrrNet():IsListening() or XrrNet():IsConnected()) then
        return not (XrrPeerWorldOrphaned and level.present())
    end
    return XrrNet():IsHost()
end

local ALIASES = {
    { "XrrIsHosted()", function() return XrrIsHosted() end, function() return XrrNet():IsListening() end },
    { "XrrIsHost()",   function() return XrrIsHost() end,   owned_world_old },
    { "XrrIsClient()", function() return XrrIsClient() end, function() return not owned_world_old() end },
}

local function check_situation(t, situation, label)
    local expected = expected_old(situation)
    for i, row in ipairs(OLD_NAMES) do
        local ok, actual = pcall(row[2])
        t.check(ok and actual == expected[i], label .. ": " .. row[1] .. " is " .. tostring(expected[i]),
                ok and tostring(actual) or ("error " .. tostring(actual)))
    end
    t.check(XrrPeering == EXPECTED_PEERING[situation], label .. ": XrrPeering is " .. tostring(EXPECTED_PEERING[situation]),
            tostring(XrrPeering))
    t.check(type(XrrOwnsWorld) == "boolean" and XrrOwnsWorld == not XrrPeering, label .. ": XrrOwnsWorld is not XrrPeering",
            tostring(XrrOwnsWorld) .. " / " .. tostring(XrrPeering))
    local bound, peering = pcall(function() return XrrNet():IsPeering() end)
    t.check(bound and peering == XrrPeering, label .. ": IsPeering() equals XrrPeering",
            bound and tostring(peering) or ("error " .. tostring(peering)))
    for _, alias in ipairs(ALIASES) do
        local ok, actual = pcall(alias[2])
        local old = alias[3]()
        t.check(ok and actual == old, label .. ": alias " .. alias[1] .. " keeps its old value " .. tostring(old),
                ok and tostring(actual) or ("error " .. tostring(actual)))
    end
end

-- flush() only asks the logger thread; the wait lets it write before the read.
local function log_lines(t)
    flush()
    t.wait(1)
    local file = io.open(getFS():update_path("$logs$", "xray_" .. (os.getenv("USERNAME") or user_name()) .. ".log"), "r")
    if not file then return {} end
    local lines = {}
    for line in file:lines() do lines[#lines + 1] = line end
    file:close()
    return lines
end

-- Our own scripts may have warned already: the count holds either way. Counted from
-- this VM's load, since the warning is per VM and the log per launch.
local function check_warns_once(t, label)
    for _ = 1, 5 do
        for _, alias in ipairs(ALIASES) do pcall(alias[2]) end
    end
    local lines = log_lines(t)
    local from = 0
    for i = #lines, 1, -1 do
        if lines[i]:find(VM_LOADED, 1, true) then from = i break end
    end
    t.check(from > 0, label .. ": this VM's load is in the log")
    for _, alias in ipairs(ALIASES) do
        local needle = "[xrRazom] deprecated: " .. alias[1] .. " "
        local count, as_error = 0, 0
        for i = from + 1, #lines do
            if lines[i]:find(needle, 1, true) then
                count = count + 1
                if lines[i]:find("!" .. needle, 1, true) then as_error = as_error + 1 end
            end
        end
        t.check(count == 1, label .. ": " .. alias[1] .. " warned once", count .. " lines")
        t.check(as_error == 0, label .. ": " .. alias[1] .. "'s warning is not an error line")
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
        check_warns_once(t, "host")
        players:SetPeerVarOf(nick, GO, "1")
        t.peers_done()
        t.wait_until(function() return XrrPeerCount == 0 end, 30, "the peer's avatar gone")
        check_situation(t, "H0", "host after the peer left")
    end,

    peer = function(t)
        local players = XrrPlayers()
        t.wait_until(function() return XrrPeerCount > 0 end, 30, "the host's avatar counted")
        check_situation(t, "P", "peer in session")
        check_warns_once(t, "peer")
        t.wait_until(function() return players:GetPeerVar(GO) == "1" end, 60, "the host's go")
        -- No wait from here on: R and O2 are read in the frame of the session end.
        XrrNet():EndSession()
        check_situation(t, "R", "peer after its session ended")
        _G.XrrPeerWorldOrphaned = true
        check_situation(t, "O2", "peer orphaned")
    end,
}

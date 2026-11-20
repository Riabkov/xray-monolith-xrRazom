-- Host + peer: the host changes level Zaton -> Jupiter while the peer's ChangeLevel
-- throws once, so handle_load_level refuses a real host transition after the host
-- cleared the peer's live mark. Passes when the peer gets live on Jupiter by any
-- route (a redirect, or a session end and rejoin); fails when it is still connected
-- on Zaton LEFT_BEHIND_SEC after the refusal. Last test of its world.
local READY  = "xrr_t_rht_ready"    -- peer -> host: "1" once the throw is armed on Zaton
local LANDED = "xrr_t_rht_landed"   -- peer -> host: "1" on Jupiter
local SEEN   = "xrr_t_rht_seen"     -- host -> peer: "1" once the host saw it live

local LEFT_BEHIND_SEC = 120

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

local function first_after(lines, from, needle)
    for i = from + 1, #lines do
        if lines[i]:find(needle, 1, true) then return i end
    end
end

local function last_of(lines, needle)
    for i = #lines, 1, -1 do
        if lines[i]:find(needle, 1, true) then return i end
    end
end

local function peer_nick_and_netid()
    local players = XrrPlayers()
    for i = 1, players:GetPeerCount() do
        if not players:IsPeerHostAt(i) then return players:GetPeerNicknameAt(i), players:GetPeerNetidAt(i) end
    end
end

return {
    save         = "test_place",
    timeout      = 600,
    join_timeout = 300,
    reloads      = true,

    host = function(t)
        local players = XrrPlayers()
        local nick, netid
        t.wait_until(function()
            nick, netid = peer_nick_and_netid()
            return nick and nick ~= ""
        end, 120, "the peer")

        if level.name() == "zaton" then
            t.wait_until(function() return players:GetPeerVarOf(nick, READY) == "1" end, 120, "the peer's armed throw")
            players:SetPeerVarOf(nick, READY, "")
            local smart = SIMBOARD.smarts_by_names["jup_b1"]
            local se = smart and alife_object(smart.id)
            if not se then t.fail("no jup_b1 smart terrain") end
            t.log("changing level to Jupiter")
            ChangeLevel(se.position, se.m_level_vertex_id, se.m_game_vertex_id, vector():set(0, 0, 0))
            t.wait(1e6)   -- this VM dies with the load
        end

        -- Reached only once the runner counted the peer's avatar here, which a peer
        -- left behind on Zaton never spawns: the runner's join wait fails instead.
        t.check(level.name() == "jupiter", "host on Jupiter", level.name())
        t.wait_until(function() return players:GetPeerVarOf(nick, LANDED) == "1" end, 120, "the peer on Jupiter")
        local lines = log_lines(t)
        local from = last_of(lines, "Host level change: broadcast done") or 0
        local live = "HOST: peer " .. netid .. " is live"
        t.wait_until(function()
            lines = log_lines(t)
            return first_after(lines, from, live) ~= nil
        end, 60, "the peer's PEER_LIVE after the transition")
        t.check(true, "peer live on the host's level after its ChangeLevel threw")
        players:SetPeerVarOf(nick, SEEN, "1")
        t.wait_until(function() return players:GetPeerVarOf(nick, LANDED) == "" end, 60, "the peer's ack")
        players:SetPeerVarOf(nick, SEEN, "")
    end,

    peer = function(t)
        local players = XrrPlayers()
        if level.name() == "zaton" then
            local mark = #log_lines(t)
            -- Throws in place of xrr_patch_common's ChangeLevel wrapper, whose first
            -- line would have cleared the suppress flag before the vanilla call threw.
            local orig = _G.ChangeLevel
            local thrown = false
            _G.ChangeLevel = function()
                _G.ChangeLevel = orig
                thrown = true
                _G.XrrSuppressTransitionNotice = nil
                error("xrr_test: ChangeLevel throws", 0)
            end
            t.defer(function() if not thrown then _G.ChangeLevel = orig end end)
            players:SetPeerVar(READY, "1")

            t.wait_until(function()
                return first_after(log_lines(t), mark, "LOAD_LEVEL | ChangeLevel not issued") ~= nil
            end, 120, "the host transition's LOAD_LEVEL to be refused")
            t.log("ChangeLevel refused for the host's transition")

            local until_ms = time_global() + LEFT_BEHIND_SEC * 1000
            while XrrNet():IsConnected() and time_global() < until_ms do t.wait(1) end
            if XrrNet():IsConnected() then
                t.check(false, "peer not left behind by a refused host transition",
                        "still connected on " .. level.name() .. " " .. LEFT_BEHIND_SEC
                        .. " s after the refusal; the host waits on it forever")
                return
            end
            -- The session ended instead: back to the menu, where the runner rejoins.
            t.log("session ended after the refusal - rejoining")
            t.wait(3)
            t.cmd("disconnect")
            t.wait(1e6)
        end

        t.check(level.name() == "jupiter", "peer on Jupiter", level.name())
        players:SetPeerVar(LANDED, "1")
        t.wait_until(function() return players:GetPeerVar(SEEN) == "1" end, 120, "the host's verdict")
        players:SetPeerVar(LANDED, "")
        t.wait(3)
    end,
}

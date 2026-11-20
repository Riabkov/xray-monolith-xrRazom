-- Host + peer: a cross-level LOAD_LEVEL whose ChangeLevel the peer refuses. The peer
-- stays where it is, and its m_data sweep re-arms there with the cache it had: the
-- transition's WORLD_CREATE is discarded with no boot in flight, so only the rollback
-- re-arms it. The refusal is forced by stubbing xrr_change_level, which handle_load_level
-- reaches through the global table.
local READY = "xrr_t_rcl_ready"   -- peer -> host: "1" once the stub is in
local DONE  = "xrr_t_rcl_done"    -- peer -> host: "ok" or what failed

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

local function peer_nick_and_netid()
    local players = XrrPlayers()
    for i = 1, players:GetPeerCount() do
        if not players:IsPeerHostAt(i) then return players:GetPeerNicknameAt(i), players:GetPeerNetidAt(i) end
    end
end

return {
    save    = "29",
    timeout = 300,

    host = function(t)
        local players = XrrPlayers()
        local nick, netid
        t.wait_until(function()
            nick, netid = peer_nick_and_netid()
            return nick and nick ~= ""
        end, 120, "the peer")
        t.wait_until(function() return players:GetPeerVarOf(nick, READY) == "1" end, 60, "the peer's stub")

        -- Another level: the peer must take the cross-level branch, not a same-level rebuild.
        if level.name() == "jupiter" then t.fail("the fixture save must not be on Jupiter") end
        local smart = SIMBOARD.smarts_by_names["jup_b1"]
        local se = smart and alife_object(smart.id)
        if not se then t.fail("no jup_b1 smart terrain") end
        t.log("sending a cross-level LOAD_LEVEL to jupiter")
        players:SendLoadLevel(netid, "jupiter", se.m_level_vertex_id, se.m_game_vertex_id,
                        se.position.x, se.position.y, se.position.z, "stalker")

        t.wait_until(function() return players:GetPeerVarOf(nick, DONE) ~= "" end, 90, "the peer's verdict")
        t.check(players:GetPeerVarOf(nick, DONE) == "ok", "peer rolled back and re-armed", players:GetPeerVarOf(nick, DONE))
        players:SetPeerVarOf(nick, READY, "")
        players:SetPeerVarOf(nick, DONE, "")
    end,

    peer = function(t)
        local players = XrrPlayers()
        local here = level.name()
        local mark = #log_lines(t)
        local orig = _G.xrr_change_level
        _G.xrr_change_level = function() return false end
        players:SetPeerVar(READY, "1")

        local lines, at
        local ok, err = pcall(function()
            t.wait_until(function()
                lines = log_lines(t)
                at = first_after(lines, mark, "LOAD_LEVEL | target=")
                return at ~= nil
            end, 60, "the host's LOAD_LEVEL")
            t.wait_until(function()
                lines = log_lines(t)
                return first_after(lines, at, "[PeerMData] sweep armed:") ~= nil
            end, 30, "the m_data sweep to re-arm")
        end)
        _G.xrr_change_level = orig
        if not ok then error(err, 0) end

        local kept  = first_after(lines, at, "host-held cache kept")
        local armed = first_after(lines, at, "[PeerMData] sweep armed:")
        local held  = armed and tonumber(lines[armed]:match("(%d+) host%-held"))
        local verdict = "ok"
        if level.name() ~= here then
            verdict = "left " .. here .. " for " .. level.name()
        elseif not kept then
            verdict = "no kept-cache apply after the refusal"
        elseif not held or held == 0 then
            verdict = "sweep armed with " .. tostring(held) .. " host-held"
        end
        t.check(verdict == "ok", "refused ChangeLevel re-armed the m_data sweep in place", verdict)
        players:SetPeerVar(DONE, verdict)
        t.wait(3)
    end,
}

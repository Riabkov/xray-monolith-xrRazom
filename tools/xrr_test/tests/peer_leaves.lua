-- Host + peer, a launch's last test: the peer ends its own session and leaves.
--   end       the peer's session end collects both report blobs from C++
--   teardown  the host drains that disconnect once and sends nothing to the closed
--             connection (the leaver is skipped from the drain on)
local GO = "xrr_t_leave_go"   -- host -> peer: "1" once the host has marked its log

local function log_lines(t)
    flush()
    t.wait(1)
    local path = getFS():update_path("$logs$", "xray_" .. (os.getenv("USERNAME") or user_name()) .. ".log")
    local file, err = io.open(path, "r")
    if not file then
        t.log("cannot read " .. tostring(path) .. ": " .. tostring(err))
        return {}
    end
    local out = {}
    for line in file:lines() do out[#out + 1] = line end
    file:close()
    return out
end

local function hits(lines, from, needle)
    local count = 0
    for i = from + 1, #lines do
        if lines[i]:find(needle, 1, true) then count = count + 1 end
    end
    return count
end

local function guest_nick()
    local players = XrrPlayers()
    for i = 1, players:GetPeerCount() do
        if not players:IsPeerHostAt(i) then return players:GetPeerNicknameAt(i) end
    end
end

local DRAIN = "[xrRazom] Peer disconnected: netid="

return {
    save    = "29",
    timeout = 180,

    host = function(t)
        local players = XrrPlayers()
        local nick = guest_nick()
        if not nick or nick == "" then t.fail("no peer") end
        local mark = #log_lines(t)
        players:SetPeerVarOf(nick, GO, "1")
        t.peers_done()
        t.wait(3)
        local lines = log_lines(t)
        t.check(hits(lines, mark, DRAIN) == 1, "the leaver's disconnect drained", hits(lines, mark, DRAIN) .. " lines")
        -- From the drain on: the transport closes the handle up to a frame before it.
        local drained = mark
        for i = mark + 1, #lines do
            if lines[i]:find(DRAIN, 1, true) then drained = i break end
        end
        t.check(hits(lines, drained, "RELIABLE SEND FAILED") == 0, "the teardown sends nothing to the leaver",
                hits(lines, drained, "RELIABLE SEND FAILED") .. " failures")
        t.check(hits(lines, mark, "(unregistered)") == 0, "the closed connection is not drained twice",
                hits(lines, mark, "(unregistered)") .. " lines")
        players:SetPeerVarOf(nick, GO, "")
    end,

    peer = function(t)
        local players = XrrPlayers()
        t.wait_until(function() return players:GetPeerVar(GO) == "1" end, 60, "the host's go")
        local ran = {}
        for _, name in ipairs({ "xrr_collect_condition_blob", "xrr_collect_stats_blob" }) do
            local orig = _G[name]
            _G[name] = function()
                local blob = orig()
                ran[name] = blob
                return blob
            end
        end
        XrrNet():EndSession()
        for _, name in ipairs({ "xrr_collect_condition_blob", "xrr_collect_stats_blob" }) do
            t.check(type(ran[name]) == "string" and ran[name] ~= "", "session end collected " .. name, tostring(ran[name]))
        end
    end,
}

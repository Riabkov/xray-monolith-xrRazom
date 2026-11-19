-- Host + peer, a launch's last test: the peer ends its own session and leaves.
--   end       the peer's session end collects both report blobs from C++
--   teardown  the host drains that disconnect once and sends nothing to the closed
--             connection (the leaver is skipped from the drain on)
local GO = "xrr_t_leave_go"   -- host -> peer: "1" once the host has marked its log

local function log_lines(t)
    flush()
    t.wait(1)
    local path = getFS():update_path("$logs$", "xray_" .. (os.getenv("USERNAME") or user_name()) .. ".log")
    local f, err = io.open(path, "r")
    if not f then
        t.log("cannot read " .. tostring(path) .. ": " .. tostring(err))
        return {}
    end
    local out = {}
    for l in f:lines() do out[#out + 1] = l end
    f:close()
    return out
end

local function hits(lines, from, needle)
    local n = 0
    for i = from + 1, #lines do
        if lines[i]:find(needle, 1, true) then n = n + 1 end
    end
    return n
end

local function guest_nick()
    local p = XrrPlayers()
    for i = 1, p:GetPeerCount() do
        if not p:IsPeerHostAt(i) then return p:GetPeerNicknameAt(i) end
    end
end

local DRAIN = "[xrRazom] Peer disconnected: netid="

return {
    save    = "29",
    timeout = 180,

    host = function(t)
        local p = XrrPlayers()
        local nick = guest_nick()
        if not nick or nick == "" then t.fail("no peer") end
        local mark = #log_lines(t)
        p:SetPeerVarOf(nick, GO, "1")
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
        p:SetPeerVarOf(nick, GO, "")
    end,

    peer = function(t)
        local p = XrrPlayers()
        t.wait_until(function() return p:GetPeerVar(GO) == "1" end, 60, "the host's go")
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

-- Host + peer: the peer's own actor-pstor capture admits exactly what the host
-- stores. (a) ~80 KB of 4 KB keys: past the 64 KB bucket, refused at capture, never
-- by the host. (x) the big keys deleted. (b) 600+ small keys in batches (rehashing
-- the pstor table): past the 256-key cap, no delete churn. (c) cleanup. Each phase
-- compares the peer's "report(...) (.. held)" with the host's "stored ... (N held)",
-- read from each role's own log.
local GO    = "xrr_t_pstor_go" -- host -> peer: phase to run ("a", "x", "b", "c")
local HELD  = "xrr_t_held"    -- peer -> host: "<phase>:<held>" once that phase is reported
local BIG_N, BIG_LEN = 20, 4000
local SMALL_BATCHES = { "s", "t" }   -- 300 keys each
local SMALL_N = 300

-- flush() only asks the logger thread; the wait lets it write before the read. The
-- file is named for the Windows user at startup; user_name() can change later.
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

-- Captures of every line after index `from` that matches pat.
local function scan(t, from, pat)
    local lines, out = log_lines(t), {}
    for i = from + 1, #lines do
        local captures = { lines[i]:match(pat) }
        if captures[1] then out[#out + 1] = captures end
    end
    return out
end

local function plain_hits(t, from, first, second)
    local lines, count = log_lines(t), 0
    for i = from + 1, #lines do
        if lines[i]:find(first, 1, true) and lines[i]:find(second, 1, true) then count = count + 1 end
    end
    return count
end

local REPORT = "%[xrRazom%]%[PeerPstor%] report%(%a[%a ]*%): (%d+) keys, (%d+) deleted %(%d+ B, (%d+) held%)"

local function peer_nick()
    local players = XrrPlayers()
    for i = 1, players:GetPeerCount() do
        if not players:IsPeerHostAt(i) then return players:GetPeerNicknameAt(i) end
    end
end

-- The peer reports every 5 s, so two ticks settle a write. A write the caps
-- refuse entirely logs no report line: nil then.
local function settle(t, from)
    t.wait(12)
    local reports = scan(t, from, REPORT)
    return reports[#reports]
end

local function all_test_keys()
    local keys = {}
    for i = 1, BIG_N do keys[#keys + 1] = string.format("xrr_t_big_%02d", i) end
    for _, batch in ipairs(SMALL_BATCHES) do
        for i = 1, SMALL_N do keys[#keys + 1] = string.format("xrr_t_%s_%03d", batch, i) end
    end
    keys[#keys + 1] = "xrr_t_last"
    return keys
end

return {
    save    = "29",
    timeout = 600,

    host = function(t)
        local players = XrrPlayers()
        local nick
        t.wait_until(function() nick = peer_nick(); return nick and nick ~= "" end, 120, "the peer")
        -- The record's nickname may be logged lowercased or as typed, so match either case.
        local who = nick:gsub("%p", "%%%0"):gsub("%a", function(letter) return "[" .. letter:lower() .. letter:upper() .. "]" end)
        local stored = "%[xrRazom%]%[PeerPstor%] " .. who
                    .. ": stored (%d+) keys, (%d+) deleted %((%d+) held%)"

        for _, phase in ipairs({ "a", "x", "b", "c" }) do
            local mark = #log_lines(t)
            players:SetPeerVarOf(nick, GO, phase)
            local held
            t.wait_until(function()
                held = players:GetPeerVarOf(nick, HELD):match("^" .. phase .. ":(%-?%d+)$")
                return held ~= nil
            end, 180, "the peer's phase " .. phase)

            local lines = scan(t, mark, stored)
            local last = lines[#lines]
            t.check(last and last[3] == held, "phase " .. phase .. ": host holds what the peer admitted",
                    string.format("host %s, peer %s", last and last[3] or "no line", held))
            t.check(plain_hits(t, mark, "[PeerPstor] " .. who .. ": key '", "dropped") == 0,
                    "phase " .. phase .. ": host refused nothing")
            if phase == "b" then
                local erased = 0
                for _, row in ipairs(lines) do erased = erased + tonumber(row[2]) end
                t.check(erased == 0, "phase b: no host deletes while keys only grew", erased .. " deleted")
            end
        end
        players:SetPeerVarOf(nick, GO, "")
        players:SetPeerVarOf(nick, HELD, "")
    end,

    peer = function(t)
        local players = XrrPlayers()
        local pst = xrr_get_actor_pstor()
        if not pst then t.fail("no actor pstor") end

        local function phase(name)
            t.wait_until(function() return players:GetPeerVar(GO) == name end, 180, "the host's go " .. name)
        end
        local function report_held(name, row)
            players:SetPeerVar(HELD, name .. ":" .. (row and row[3] or "-1"))
        end

        phase("a")
        local mark = #log_lines(t)
        for i = 1, BIG_N do
            pst[string.format("xrr_t_big_%02d", i)] = string.rep(string.char(96 + i), BIG_LEN)
        end
        local report = settle(t, mark)
        t.check(report ~= nil, "a: the big keys reported")
        t.check(plain_hits(t, mark, "key 'xrr_t_big_", "over bucket cap at capture") > 0,
                "a: bucket overflow refused at capture")
        report_held("a", report)

        phase("x")
        mark = #log_lines(t)
        for i = 1, BIG_N do pst[string.format("xrr_t_big_%02d", i)] = nil end
        report_held("x", settle(t, mark))

        phase("b")
        mark = #log_lines(t)
        for _, batch in ipairs(SMALL_BATCHES) do
            for i = 1, SMALL_N do pst[string.format("xrr_t_%s_%03d", batch, i)] = i end
            settle(t, mark)
        end
        pst["xrr_t_last"] = 1
        settle(t, mark)
        local reports = scan(t, mark, REPORT)
        local deleted = 0
        for _, row in ipairs(reports) do deleted = deleted + tonumber(row[2]) end
        t.check(deleted == 0, "b: no deletes while keys only grew", deleted .. " deleted")
        t.check(plain_hits(t, mark, "[PeerPstor]", "-key cap at capture") > 0, "b: count cap refused at capture")
        report_held("b", reports[#reports])

        phase("c")
        mark = #log_lines(t)
        for _, key in ipairs(all_test_keys()) do pst[key] = nil end
        report_held("c", settle(t, mark))
        t.wait(3)
    end,
}

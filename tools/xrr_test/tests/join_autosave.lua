-- Host + peer, save "29" (its sidecar is skipped, so the peer creates a character): the new
-- character's first PEER_LIVE arms one host autosave, whose sidecar holds the peer's record.
-- The host then loads that autosave: the peer is detached into the loaded world as a known
-- player (served a save-load WORLD_CREATE, never reset) and makes no second character select.
local LOADING = "join_autosave: loading "         -- host log, then the save name
local WAITING = "join_autosave: waiting for the host's load"   -- peer log
local ARMED   = "[xrRazom] join autosave armed for new character '"
local SAVED   = "[xrRazom] join autosave: save "

local function obj(id) return id and level.object_by_id(id) end

-- The roster calls are 1-based.
local function peer_slot()
    local players = XrrPlayers()
    for i = 1, players:GetPeerCount() do
        if not players:IsPeerHostAt(i) then
            return players:GetPeerNicknameAt(i), players:GetPeerLocalIdAt(i), players:GetPeerNetidAt(i)
        end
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

local function last_index(lines, needle)
    for i = #lines, 1, -1 do
        if lines[i]:find(needle, 1, true) then return i end
    end
end

local function count_between(lines, from, to, needle, also)
    local count = 0
    for i = from + 1, (to or #lines + 1) - 1 do
        local line = lines[i]:lower()
        if line:find(needle:lower(), 1, true) and (not also or line:find(also:lower(), 1, true)) then
            count = count + 1
        end
    end
    return count
end

local function read_sidecar(save)
    local file = io.open(getFS():update_path("$game_saves$", "") .. save .. ".xrr_peers", "rb")
    if not file then return nil end
    local data = file:read("*a")
    file:close()
    return data
end

local function host_first_entry(t, nick)
    local lines, saved_at
    t.wait_until(function()
        lines = log_lines(t)
        saved_at = last_index(lines, SAVED)
        return saved_at ~= nil
    end, 60, "the join autosave")

    local selected = last_index(lines, "PEER_CHARACTER_SELECT: nick=" .. nick .. " ")
    if not selected then t.fail("no PEER_CHARACTER_SELECT line: the peer did not create a character (save 29)") end
    t.check(count_between(lines, selected, nil, ARMED, nick .. "'") == 1,
            "the new character armed the autosave once")
    t.check(count_between(lines, selected, nil, SAVED) == 1, "one join autosave was written")

    local save = lines[saved_at]:match("join autosave: save (.+)$")
    local data = save and read_sidecar(save)
    t.check(data ~= nil, "the autosave has a sidecar", tostring(save) .. ".xrr_peers")
    t.check(data ~= nil and data:lower():find(nick:lower(), 1, true) ~= nil,
            "the autosave's sidecar holds the new character")

    t.log(LOADING .. tostring(save))
    for _ = 1, 3 do
        t.cmd("load " .. save)
        t.wait(5)   -- this VM dies with the load
    end
    t.fail("the load of " .. tostring(save) .. " never started")
end

return {
    save         = "29",
    timeout      = 600,
    join_timeout = 400,
    reloads      = true,

    host = function(t)
        local nick, avatar, netid
        t.wait_until(function()
            nick, avatar, netid = peer_slot()
            return nick and nick ~= "" and obj(avatar)
        end, 300, "the peer's avatar")

        local lines = log_lines(t)
        local from = last_index(lines, LOADING)
        if not from then return host_first_entry(t, nick) end

        t.check(count_between(lines, from, nil, "save-load notify: WORLD_CREATE sent to '" .. nick .. "'") == 1,
                "the loaded autosave kept the peer: it was served the loaded world")
        t.check(count_between(lines, from, nil, "SESSION_RESET (no data) sent to '" .. nick .. "'") == 0,
                "the peer was not reset as unknown")
        t.check(count_between(lines, from, nil, "PEER_CHARACTER_SELECT: nick=" .. nick .. " ") == 0,
                "no second character select after the load")

        -- A wrong arm happens at PEER_LIVE and its save lands one delay later.
        local live = "HOST: peer " .. netid .. " is live"
        t.wait_until(function()
            lines = log_lines(t)
            local live_at = last_index(lines, live)
            return live_at ~= nil and live_at > from
        end, 60, "the returning peer's PEER_LIVE")
        t.wait(7)   -- past XRR_JOIN_AUTOSAVE_DELAY_MS
        lines = log_lines(t)
        t.check(count_between(lines, from, nil, ARMED) == 0, "a returning player arms no autosave")
        t.check(count_between(lines, from, nil, SAVED) == 0, "a returning player writes no join autosave")
    end,

    peer = function(t)
        local lines = log_lines(t)
        if last_index(lines, WAITING) then return end
        t.log(WAITING)
        t.wait(1e6)   -- the host's load detaches this world; the runner rejoins
    end,
}

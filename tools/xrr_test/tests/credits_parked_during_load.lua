-- Host + peer, save "test_place" (Zaton) -> Jupiter: credits sent while the peer is world-reachable
-- but before its progress restore. With the peer's CLIENT_READY held, the runner's wait for its avatar
-- blocks host(t), so an actor_on_update callback registered on the host's Jupiter load sends a 700
-- reward, a self_repairs increment (rank 7, reputation 3) and a 300 transfer, then releases the hold.
-- The peer parks each once and replays them after the restore; it and the host's record (its save's
-- sidecar) end exactly that much over Zaton, the host 300 poorer. Rank totals are base Anomaly's
-- (GAMMA scales increment_rank). No achievement: ACHIEVEMENT_EARNED's reach is READY.
local DEST_LEVEL = "jupiter"
local DEST_SMART = "jup_b1"
local HOLD_FRAMES = 20000
local HELD_SEC    = 180   -- the host's first Jupiter update to the held CLIENT_READY: the peer's load
local SEND_SEC    = 30

local REWARD_TASK  = "xrr_test_credit_reward"
local REWARD_MONEY = 700
local STAT_KEY     = "self_repairs"
local STAT_RANK    = 7
local STAT_REP     = 3
local TRANSFER     = 300
local RECORD_SAVE  = "xrr_t_credits_record"

local BASE   = "xrr_t_cpl_base"     -- peer -> host, read back on Jupiter: "<run>:<money>,<rank>,<rep>,<stat>"
local TOTALS = "xrr_t_cpl_totals"   -- peer -> host: "<run>:<money>,<rank>,<rep>,<stat>"
local DONE   = "xrr_t_cpl_done"     -- peer -> host: "<run>:ok" / "<run>:fail"
local KEYS = { BASE, TOTALS, DONE }

local CHANGING = "credits_parked_during_load: changing level with the CLIENT_READY hold armed"
local HOLD_ON  = "[xrRazom][test] CLIENT_READY hold on"
local HOLD_OFF = "[xrRazom][test] CLIENT_READY hold off"
local SENT     = "[xrRazom][money] sent " .. TRANSFER .. " to peer "

local function cli_arg(name)
    local args = command_line()
    return args:match("%-" .. name .. "%s+\"([^\"]+)\"") or args:match("%-" .. name .. "%s+(%S+)")
end

-- Peer vars persist in a save's sidecar: every value carries this launch's stamp.
local RUN = cli_arg("xrr_run") or "1"
local function stamped(value) return RUN .. ":" .. value end
local function unstamp(value)
    local prefix = RUN .. ":"
    if value and value:sub(1, #prefix) == prefix then return value:sub(#prefix + 1) end
    return nil
end

local function numbers(text)
    local out = {}
    for digits in (text or ""):gmatch("%-?%d+") do out[#out + 1] = tonumber(digits) end
    return out
end

local function read_log()
    local file = io.open(getFS():update_path("$logs$", "xray_" .. (os.getenv("USERNAME") or user_name()) .. ".log"), "r")
    if not file then return {} end
    local out = {}
    for line in file:lines() do out[#out + 1] = line end
    file:close()
    return out
end

-- flush() only asks the logger thread; the wait lets it write before the read.
local function log_lines(t)
    flush()
    t.wait(1)
    return read_log()
end

local function last_index(lines, needle)
    for i = #lines, 1, -1 do
        if lines[i]:find(needle, 1, true) then return i end
    end
end

-- Skips the test's own lines: they quote the lines they report.
local function first_after(lines, from, ...)
    local needles = { ... }
    for i = (from or 0) + 1, #lines do
        local all = not lines[i]:find("[xrr_test]", 1, true)
        for _, needle in ipairs(needles) do
            if not lines[i]:find(needle, 1, true) then all = false break end
        end
        if all then return i end
    end
end

local function count_between(lines, from, to, ...)
    local count, at = 0, from or 0
    while true do
        at = first_after(lines, at, ...)
        if not at or (to and at > to) then return count end
        count = count + 1
    end
end

-- The record of `nick` in a host save's .xrr_peers sidecar, walked in XrrPeerDb::save's order.
local SIDECAR_VERSION = 20
local function sidecar_record(save, nick)
    local file = io.open(getFS():update_path("$game_saves$", "") .. save .. ".xrr_peers", "rb")
    if not file then return nil, "no " .. save .. ".xrr_peers" end
    local data = file:read("*a")
    file:close()
    local pos = 1
    local function skip(count) pos = pos + count end
    local function uint(count)
        local value = 0
        for i = count, 1, -1 do value = value * 256 + data:byte(pos + i - 1) end
        pos = pos + count
        return value
    end
    local function int32()
        local value = uint(4)
        return value >= 2147483648 and value - 4294967296 or value
    end
    local function text()
        local stop = data:find("\0", pos, true)
        local value = data:sub(pos, stop - 1)
        pos = stop + 1
        return value
    end
    local function walk()
        skip(4)
        local version = uint(4)
        if version ~= SIDECAR_VERSION then
            return nil, "sidecar version " .. version .. ", the reader knows " .. SIDECAR_VERSION
        end
        for _ = 1, uint(4) do
            local record = { nick = text() }
            skip(8)
            for _ = 1, 6 do text() end
            skip(2)
            text()
            skip(28)
            record.money = uint(4)
            for _ = 1, 4 do text() end
            skip(1)
            for _ = 1, uint(2) do
                skip(4)
                text()
                skip(13)
                for _ = 1, uint(1) do text() end
                if uint(1) ~= 0 then skip(uint(2)) end
                skip(4)
                text()
            end
            record.reputation = int32()
            record.rank = int32()
            skip(uint(2) * 5)
            skip(uint(2) * 6)
            record.stats = text()
            text()
            text()
            for _ = 1, uint(2) do text() text() end
            for _ = 1, 2 do
                for _ = 1, uint(2) do text() skip(uint(2)) end
            end
            skip(18)
            if record.nick:lower() == nick:lower() then return record end
        end
        return nil, "no record for " .. nick
    end
    local ok, record, why = pcall(walk)
    if not ok then return nil, "unreadable sidecar: " .. tostring(record) end
    return record, why
end

local function stat_in(blob) return tonumber((blob or ""):match(STAT_KEY .. ":(%-?%d+)")) end

-- Money, rank and reputation from the host's last record line for `netid`, the stat from a save's
-- sidecar; nothing marks a stats report's arrival, so it saves until the record shows `want`.
local function host_record(t, nick, netid, want)
    local progress, stat, why
    for _ = 1, 4 do
        local mark = #log_lines(t)
        t.cmd("save " .. RECORD_SAVE)
        local lines
        t.wait_until(function()
            lines = log_lines(t)
            return first_after(lines, mark, "[xrRazom][PeerDb] Saved ", RECORD_SAVE .. ".xrr_peers") ~= nil
        end, 30, "the sidecar of " .. RECORD_SAVE)
        local line = last_index(lines, "[xrRazom][progress] record peer=" .. netid .. " ")
        local money, rank, rep = (line and lines[line] or ""):match("money=(%-?%d+) rank=(%-?%d+) rep=(%-?%d+)")
        progress = money and (money .. "," .. rank .. "," .. rep)
        local record
        record, why = sidecar_record(RECORD_SAVE, nick)
        stat = record and stat_in(record.stats)
        if progress == want[1] .. "," .. want[2] .. "," .. want[3] and stat == want[4] then break end
        t.wait(3)
    end
    return tostring(progress or "no record line") .. "," .. tostring(stat or why)
end

local function own_totals()
    return { db.actor:money(), db.actor:character_rank(), db.actor:character_reputation(),
             game_statistics.get_statistic_count(STAT_KEY) }
end

local function peer_nick()
    local players = XrrPlayers()
    for i = 1, players:GetPeerCount() do
        if not players:IsPeerHostAt(i) then return players:GetPeerNicknameAt(i) end
    end
end

-- Host, destination level: written by drive_window, read by host(t) once the peer is Ready.
local window = {}

local next_poll = 0
local function drive_window()
    if time_global() < next_poll then return end
    next_poll = time_global() + 500
    -- The previous poll's flush has been written by now.
    local lines = read_log()
    flush()
    local function stop(why)
        window.error = why
        window.done = true
        exec_console_cmd("xrr_test_hold_client_ready 0")
        UnregisterScriptCallback("actor_on_update", drive_window)
    end
    window.started = window.started or time_global()
    local mark = last_index(lines, CHANGING)
    if not mark then
        if time_global() - window.started > 5000 then stop("no transition marker in this launch") end
        return
    end
    if not window.netid then
        for i = mark + 1, #lines do
            window.netid = lines[i]:match("%[xrRazom%]%[test%] CLIENT_READY from peer (%d+) held until frame ")
            if window.netid then window.held_at = i break end
        end
        if not window.netid then
            if time_global() - window.started > HELD_SEC * 1000 then stop("no CLIENT_READY was held") end
            return
        end
        window.held_time = time_global()
        window.avatars = XrrPlayers():GetPeerCount()
        window.money_before = db.actor:money()
        XrrAlife():SendQuestReward(REWARD_TASK, REWARD_MONEY, "")
        XrrPda():SendStatIncrement(window.netid, STAT_KEY, 1, STAT_RANK, STAT_REP)
        window.sent = XrrPlayers():SendMoneyTransfer(window.netid, TRANSFER)
        window.money_after_send = db.actor:money()
        return
    end
    if first_after(lines, window.held_at, SENT .. window.netid .. " (host sender)") then return stop(nil) end
    if time_global() - window.held_time > SEND_SEC * 1000 then stop("the transfer's sent line never appeared") end
end

if (cli_arg("xrr_role") or "host") == "host" and level.present() and level.name() == DEST_LEVEL then
    RegisterScriptCallback("actor_on_update", drive_window)
end

return {
    save         = "test_place",
    timeout      = 600,
    join_timeout = 400,
    reloads      = true,

    host = function(t)
        local players = XrrPlayers()
        local nick
        t.wait_until(function() nick = peer_nick(); return nick and nick ~= "" end, 120, "the peer's nickname")
        local function hear(key) return unstamp(players:GetPeerVarOf(nick, key)) end
        t.defer(function() t.cmd("xrr_test_hold_client_ready 0") end)

        if level.name() == "zaton" then
            -- Cascade credit on the avatar would move the peer's rank under the exact totals.
            t.clear_hostiles()
            t.wait_until(function() return #numbers(hear(BASE)) == 4 end, 60, "the peer's Zaton totals")
            local before = #log_lines(t)
            t.cmd("xrr_test_hold_client_ready " .. HOLD_FRAMES)
            t.wait_until(function() return first_after(log_lines(t), before, HOLD_ON) ~= nil end, 10,
                         "the CLIENT_READY hold (is the hook registered?)")
            local target = SIMBOARD.smarts_by_names[DEST_SMART]
            local se = target and alife_object(target.id)
            if not se then t.fail("no " .. DEST_SMART .. " smart terrain") end
            t.log(CHANGING)
            ChangeLevel(se.position, se.m_level_vertex_id, se.m_game_vertex_id, vector():set(0, 0, 0))
            t.wait(1e6)   -- this VM dies with the load
        end

        t.check(level.name() == DEST_LEVEL, "host on " .. DEST_LEVEL, level.name())
        t.defer(function() for _, key in ipairs(KEYS) do players:SetPeerVarOf(nick, key, "") end end)
        t.wait_until(function() return window.done end, 30, "the window driver")
        t.check(window.error == nil, "the window driver ran to the end", window.error)
        t.check(window.avatars == 0, "the peer had no avatar here inside the window", tostring(window.avatars))
        t.check(window.sent == TRANSFER and window.money_after_send == (window.money_before or 0) - TRANSFER,
                "the host paid the transfer as it went",
                string.format("sent=%s money %s -> %s", tostring(window.sent), tostring(window.money_before),
                              tostring(window.money_after_send)))

        local lines = log_lines(t)
        local mark = last_index(lines, CHANGING) or 0
        local sent = first_after(lines, mark, SENT)
        local released = sent and first_after(lines, sent, HOLD_OFF)
        local processed = first_after(lines, mark, "[xrRazom][Server] Client ready: id=")
        t.check(released ~= nil and processed ~= nil and released < processed,
                "the credits went out inside the hold, the CLIENT_READY was processed after it",
                string.format("sent=%s released=%s processed=%s", tostring(sent), tostring(released), tostring(processed)))
        t.check(count_between(lines, mark, nil, SENT) == 1, "the host sent the transfer once")

        t.wait_until(function() return hear(DONE) ~= nil and hear(DONE) ~= "" end, 180, "the peer's verdict")
        t.check(hear(DONE) == "ok", "the peer judged its credits", tostring(hear(DONE)))
        t.check(window.money_before ~= nil and db.actor:money() == window.money_before - TRANSFER,
                "the host is the transfer poorer, once", tostring(window.money_before) .. " -> " .. db.actor:money())
        local totals = numbers(hear(TOTALS))
        if #totals == 4 then
            local record = host_record(t, nick, window.netid or "?", totals)
            t.check(record == table.concat(totals, ","), "the host's record equals the peer's totals",
                    "record " .. tostring(record) .. ", peer " .. table.concat(totals, ","))
        else
            t.check(false, "the peer reported its totals", tostring(hear(TOTALS)))
        end
        t.peers_done()
    end,

    peer = function(t)
        local players = XrrPlayers()
        local function hear(key) return unstamp(players:GetPeerVar(key)) end

        if level.name() == "zaton" then
            -- The polls report every half second; the record must hold these before the move.
            t.wait(3)
            players:SetPeerVar(BASE, stamped(table.concat(own_totals(), ",")))
            t.wait(1e6)   -- the host changes level; this VM dies with the load
        end

        local all_ok = true
        local function check(cond, what, detail)
            if not cond then all_ok = false end
            t.check(cond and true or false, what, detail)
        end

        check(level.name() == DEST_LEVEL, "peer on " .. DEST_LEVEL, level.name())
        local base = numbers(hear(BASE))
        local want = #base == 4 and { base[1] + REWARD_MONEY + TRANSFER, base[2] + STAT_RANK, base[3] + STAT_REP, base[4] + 1 } or nil
        check(want ~= nil, "the Zaton totals came back from PeerDb", tostring(hear(BASE)))
        local deadline = time_global() + 30000
        while want and own_totals()[1] ~= want[1] and time_global() < deadline do t.wait(0.5) end
        t.wait(2)

        local lines = log_lines(t)
        local from = last_index(lines, "[xrRazom] LOAD_LEVEL | target=" .. DEST_LEVEL .. " lvid=")
        check(from ~= nil, "the transition's LOAD_LEVEL is in the log", "no LOAD_LEVEL line")
        from = from or 0
        local cleared = first_after(lines, from, "[xrRazom][credit] progress latch cleared (LOAD_LEVEL)")
        local restored = first_after(lines, from, "[xrRazom][credit] progress latch set (PEER_STATS restore)")
        local replayed = restored and first_after(lines, restored, "[xrRazom][credit] replayed ")
        check(cleared ~= nil, "LOAD_LEVEL cleared the progress latch", "no latch-cleared line")
        check(restored ~= nil, "the restore set the latch", "no latch-set line")
        for _, name in ipairs({ "Q_REWARD", "STAT_INC", "MONEY_XFER" }) do
            local parked = count_between(lines, from, replayed or restored, "[xrRazom][credit] parked " .. name .. " ")
            check(parked == 1, name .. " parked once before the replay", parked .. " park line(s)")
        end
        local parked_all = count_between(lines, from, replayed or restored, "[xrRazom][credit] parked ")
        local replay_count = replayed and tonumber(lines[replayed]:match("replayed (%d+) parked credits"))
        check(replay_count ~= nil and replay_count == parked_all, "every parked credit replayed in one pass",
              string.format("replayed %s of %d parked", tostring(replay_count), parked_all))
        check(count_between(lines, restored or from, nil, "[xrRazom][credit] replayed ") == 1, "one replay pass")
        local restore = first_after(lines, from, "[xrRazom][progress] restore rank=")
        check(restore ~= nil and restored ~= nil and restore < restored, "the money and rank restore preceded the latch",
              string.format("restore=%s latch=%s", tostring(restore), tostring(restored)))
        local reward = restored and first_after(lines, restored, "OnQuestReward task=" .. REWARD_TASK)
        check(reward ~= nil and replayed ~= nil and reward < replayed, "the reward applied in the replay",
              string.format("latch=%s reward=%s replay=%s", tostring(restored), tostring(reward), tostring(replayed)))
        check(count_between(lines, from, nil, "OnQuestReward task=" .. REWARD_TASK) == 1, "the reward applied once")
        check(count_between(lines, from, nil, "[xrRazom][money] received " .. TRANSFER .. " from 0") == 1,
              "the host's transfer received once")

        local now = own_totals()
        if want then
            check(now[1] == want[1], "money: the Zaton value + reward + transfer", string.format("%d, want %d", now[1], want[1]))
            check(now[2] == want[2], "rank: the Zaton value + the stat's", string.format("%d, want %d", now[2], want[2]))
            check(now[3] == want[3], "reputation: the Zaton value + the stat's", string.format("%d, want %d", now[3], want[3]))
            check(now[4] == want[4], STAT_KEY .. ": the Zaton count + 1", string.format("%d, want %d", now[4], want[4]))
        end

        players:SetPeerVar(TOTALS, stamped(table.concat(now, ",")))
        players:SetPeerVar(DONE, stamped(all_ok and "ok" or "fail"))
        t.wait(3)
    end,
}

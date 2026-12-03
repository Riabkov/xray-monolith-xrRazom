-- Host + peer, save "test_place" (Zaton) -> Jupiter: the scope column of net/xrr_msg_table.h at
-- a cross-level LOAD_LEVEL. The peer holds its non-join-flow dispatch (xrr_test_hold_dispatch), so
-- what the host sends before ChangeLevel is still queued when LOAD_LEVEL moves the drop watermark:
-- CONT_READY must be dropped; FORCED_TASK, MAP_SPOT_D, SQUAD_REG and the credits ACHV_EARN (iron_curtain,
-- 40000 and its game_statistics rank), Q_REWARD (500, a bandage, @increase_rank:5), STAT_INC (rank 7, reputation 3) and MONEY_XFER
-- (300) kept. Each credit is parked until the Jupiter restore and replayed once: the peer and the
-- host's record (its save's sidecar) end exactly that much over Zaton, the host 300 poorer. Rank
-- totals are base Anomaly's; GAMMA scales increment_rank. The verdict's task id is held by nobody.
local READY   = "xrr_t_scope_ready"    -- peer -> host: "<run>:1" live on Zaton
local STASH   = "xrr_t_scope_stash"    -- host -> peer: "<run>:<box id>", marked
local SPOT    = "xrr_t_scope_spot"     -- peer -> host: "<run>:1" the mark arrived
local PHASE   = "xrr_t_scope_phase"    -- host -> peer: "<run>:hold"
local HELD    = "xrr_t_scope_held"     -- peer -> host: "<run>:1" holding, box requested
local SQUAD   = "xrr_t_scope_squad"    -- host -> peer (via PeerDb across the move): "<run>:<squad id>"
local BASE    = "xrr_t_scope_base"     -- peer, read back on Jupiter: "<run>:<money>,<rank>,<rep>,<stat>,<bandages>"
local PAID    = "xrr_t_scope_paid"     -- host, read back on Jupiter: "<run>:<money before the transfer>"
local TOTALS  = "xrr_t_scope_totals"   -- peer -> host: "<run>:<money>,<rank>,<rep>,<stat>"
local DONE    = "xrr_t_scope_done"     -- peer -> host: "<run>:ok" / "<run>:fail"
local KEYS = { READY, STASH, SPOT, PHASE, HELD, SQUAD, BASE, PAID, TOTALS, DONE }

local SPOT_TYPE    = "treasure"
local TASK_ID      = "xrr_test_scope_task"
local REWARD_TASK  = "xrr_test_scope_reward"
local REWARD_ITEM  = "bandage"
local REWARD_MONEY = 500
local REWARD_RANK  = 5
local STAT_KEY     = "self_repairs"
local STAT_RANK    = 7
local STAT_REP     = 3
local TRANSFER     = 300
local ACHIEVEMENT  = "iron_curtain"
local ACHIEVEMENT_MONEY = 40000
local HOLD_FRAMES  = 20000
local RECORD_SAVE  = "xrr_t_scope_record"
local QUEUEING     = "scope_survives_transition: queueing the held messages"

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

-- Sums the dropped and kept counts of every drop line after `from`.
local function drop_counts(lines, from)
    local dropped, kept = {}, {}
    local function add(into, list)
        for name, count in list:gmatch("([%w_]+):(%d+)") do
            into[name] = (into[name] or 0) + tonumber(count)
        end
    end
    for i = from + 1, #lines do
        local rest = lines[i]:match("inbound queue: dropped %d+ messages that preceded LOAD_LEVEL on the wire:(.*)$")
        if rest then
            local drop_part, kept_part = rest:match("^(.-)|%s*kept %d+:(.*)$")
            add(dropped, drop_part or rest)
            if kept_part then add(kept, kept_part) end
        end
    end
    return dropped, kept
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

-- A treasure box both worlds hold (non-creatures ride the save) and nothing marks yet.
local function unmarked_stash_box()
    for id in pairs(treasure_manager.caches or {}) do
        if alife_object(id) and level.map_has_object_spot(id, SPOT_TYPE) == 0 then return id end
    end
end

local function count_item(section)
    local count = 0
    db.actor:iterate_inventory(function(_, item) if item:section() == section then count = count + 1 end end, db.actor)
    return count
end

local function own_totals()
    return { db.actor:money(), db.actor:character_rank(), db.actor:character_reputation(),
             game_statistics.get_statistic_count(STAT_KEY) }
end

local function peer_slot()
    local players = XrrPlayers()
    for i = 1, players:GetPeerCount() do
        if not players:IsPeerHostAt(i) then
            return players:GetPeerNicknameAt(i), players:GetPeerLocalIdAt(i), players:GetPeerNetidAt(i)
        end
    end
end

return {
    save         = "test_place",
    timeout      = 600,
    join_timeout = 400,
    reloads      = true,

    host = function(t)
        local players = XrrPlayers()
        local nick, avatar, netid
        t.wait_until(function()
            nick, avatar, netid = peer_slot()
            return nick and nick ~= "" and level.object_by_id(avatar)
        end, 120, "the peer's avatar")
        local function say(key, value) players:SetPeerVarOf(nick, key, value) end
        local function hear(key) return unstamp(players:GetPeerVarOf(nick, key)) end

        if level.name() == "zaton" then
            if game_statistics.has_actor_achievement(ACHIEVEMENT) then
                t.fail("the host has " .. ACHIEVEMENT .. ": its join bulk would unlock it silently on the peer")
            end
            -- Cascade credit on the avatar would move the peer's rank under the exact totals.
            t.clear_hostiles()
            t.wait_until(function() return hear(READY) == "1" end, 120, "the peer live on Zaton")

            local box = unmarked_stash_box()
            if not box then t.fail("no unmarked treasure box in this save") end
            level.map_add_object_spot_ser(box, SPOT_TYPE, "xrr_test scope stash")
            say(STASH, stamped(tostring(box)))
            t.wait_until(function() return hear(SPOT) == "1" end, 60, "the mark on the peer's map")

            say(PHASE, stamped("hold"))
            t.wait_until(function() return hear(HELD) == "1" end, 60, "the peer's hold and box request")
            local reply = "send_container_ready: id=" .. box .. " kind=0 "
            t.wait_until(function() return last_index(log_lines(t), reply) ~= nil end, 30,
                         "the CONTAINER_READY reply to the peer")

            -- Everything below lands in the peer's held queue, ahead of LOAD_LEVEL.
            t.log(QUEUEING)
            XrrAlife():SendForcedTaskState(TASK_ID, 1)
            level.map_remove_object_spot(box, SPOT_TYPE)
            XrrPda():SendAchievementEarned(ACHIEVEMENT)
            XrrAlife():SendQuestReward(REWARD_TASK, REWARD_MONEY, REWARD_ITEM .. ",@increase_rank:" .. REWARD_RANK)
            XrrPda():SendStatIncrement(netid, STAT_KEY, 1, STAT_RANK, STAT_REP)
            local before_transfer = db.actor:money()
            say(PAID, stamped(tostring(before_transfer)))
            local sent = XrrPlayers():SendMoneyTransfer(netid, TRANSFER)
            t.check(sent == TRANSFER and db.actor:money() == before_transfer - TRANSFER,
                    "the host paid the transfer once, as it went",
                    string.format("sent=%s money %d -> %d", tostring(sent), before_transfer, db.actor:money()))
            local before = #log_lines(t)
            local smart = SIMBOARD.smarts_by_names["zat_sim_8"]
            local squad = smart and SIMBOARD:create_squad(smart, "stalker_sim_squad_novice")
            if not squad then t.fail("no squad created at zat_sim_8") end
            say(SQUAD, stamped(tostring(squad.id)))
            t.wait_until(function()
                local lines = log_lines(t)
                for i = before + 1, #lines do
                    local upserts = lines[i]:match("%[xrRazom%]%[SQD%] scan t=%d+: (%d+) upsert")
                    if upserts and tonumber(upserts) > 0 then return true end
                end
                return false
            end, 30, "a squad registry upsert after the new squad")

            local target = SIMBOARD.smarts_by_names["jup_b1"]
            local se = target and alife_object(target.id)
            if not se then t.fail("no jup_b1 smart terrain") end
            t.log("changing level to Jupiter with the peer's dispatch held")
            ChangeLevel(se.position, se.m_level_vertex_id, se.m_game_vertex_id, vector():set(0, 0, 0))
            t.wait(1e6)   -- this VM dies with the load
        end

        t.check(level.name() == "jupiter", "host on Jupiter", level.name())
        t.defer(function() for _, key in ipairs(KEYS) do say(key, "") end end)
        local lines = log_lines(t)
        local queued = last_index(lines, QUEUEING) or 0
        local sends = count_between(lines, queued, nil, "[xrRazom][money] sent " .. TRANSFER .. " to peer " .. netid .. " (host sender)")
        t.check(sends == 1, "the host's transfer went once", sends .. " sent line(s)")
        local paid = tonumber(hear(PAID) or "")
        t.check(paid ~= nil and db.actor:money() == paid - TRANSFER, "the host is the transfer poorer, once",
                tostring(paid) .. " -> " .. db.actor:money())

        t.wait_until(function() return hear(DONE) ~= nil and hear(DONE) ~= "" end, 180, "the peer's verdict")
        t.check(hear(DONE) == "ok", "the peer judged the scope marks and its credits", tostring(hear(DONE)))
        local totals = numbers(hear(TOTALS))
        if #totals == 4 then
            local record = host_record(t, nick, netid, totals)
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
            players:SetPeerVar(READY, stamped("1"))
            local box
            t.wait_until(function() box = tonumber(hear(STASH) or ""); return box ~= nil end, 120, "the host's stash box")
            t.wait_until(function() return level.map_has_object_spot(box, SPOT_TYPE) ~= 0 end, 30, "the stash mark")
            players:SetPeerVar(SPOT, stamped("1"))
            t.wait_until(function() return hear(PHASE) == "hold" end, 60, "the host's cue to hold")
            if game_statistics.has_actor_achievement(ACHIEVEMENT) then t.fail("the peer already has " .. ACHIEVEMENT) end
            local base = own_totals()
            base[5] = count_item(REWARD_ITEM)
            players:SetPeerVar(BASE, stamped(table.concat(base, ",")))
            t.cmd("xrr_test_hold_dispatch " .. HOLD_FRAMES)
            XrrWorld():RequestContainerContents(box, 0)
            players:SetPeerVar(HELD, stamped("1"))
            t.wait(1e6)   -- the host changes level; this VM dies with the load
        end

        local all_ok = true
        local function check(cond, what, detail)
            if not cond then all_ok = false end
            t.check(cond and true or false, what, detail)
        end

        check(level.name() == "jupiter", "peer on Jupiter", level.name())
        local box = tonumber(hear(STASH) or "")
        local squad
        t.wait_until(function() squad = tonumber(hear(SQUAD) or ""); return squad ~= nil end, 60,
                     "the squad id, restored from PeerDb")

        local lines = log_lines(t)
        local hold_on = last_index(lines, "[xrRazom][test] dispatch hold on")
        check(hold_on ~= nil, "the dispatch hold was set", "no hold line")
        hold_on = hold_on or 0
        local released = first_after(lines, hold_on, "dispatch hold released: LOAD_LEVEL moved the drop watermark")
        check(released ~= nil, "the hold ended at LOAD_LEVEL, not at its frame cap", "no release line")

        local dropped, kept = drop_counts(lines, hold_on)
        check((dropped.CONT_READY or 0) >= 1, "CONTAINER_READY dropped (LEVEL)", tostring(dropped.CONT_READY))
        check((kept.CONT_READY or 0) == 0, "CONTAINER_READY not kept", tostring(kept.CONT_READY))
        for _, name in ipairs({ "FORCED_TASK", "MAP_SPOT_D", "SQUAD_REG", "ACHV_EARN", "Q_REWARD", "STAT_INC", "MONEY_XFER" }) do
            check((kept[name] or 0) >= 1, name .. " kept (WORLD)", tostring(kept[name]))
            check((dropped[name] or 0) == 0, name .. " not dropped", tostring(dropped[name]))
        end

        -- Applied after the load, not before it.
        local verdict = first_after(lines, released or hold_on, "OnForcedTaskState player=")
        check(verdict ~= nil and lines[verdict]:find("task=" .. TASK_ID, 1, true) ~= nil,
              "the verdict applied on Jupiter", verdict and lines[verdict] or "no line")
        local deadline = time_global() + 20000
        while box and level.map_has_object_spot(box, SPOT_TYPE) ~= 0 and time_global() < deadline do t.wait(0.5) end
        check(box and level.map_has_object_spot(box, SPOT_TYPE) == 0, "the stash mark removed on Jupiter",
              "box " .. tostring(box))
        local anchor = squad and XrrAlife():SquadAnchor(squad)
        check(anchor ~= nil and anchor ~= 65535, "the new squad is in the peer's registry", tostring(anchor))

        -- Each credit parked once before the restore, replayed once after it.
        local base = numbers(hear(BASE))
        -- game_statistics' earn callback adds the achievement's own rank and reputation.
        local earned = game_statistics.actor_achievements[ACHIEVEMENT] or {}
        local earned_rank, earned_rep = earned.rank or 0, earned.rept or 0
        local want = #base == 5 and { base[1] + REWARD_MONEY + TRANSFER + ACHIEVEMENT_MONEY,
                                      base[2] + REWARD_RANK + STAT_RANK + earned_rank,
                                      base[3] + STAT_REP + earned_rep, base[4] + 1 } or nil
        check(want ~= nil, "the Zaton totals came back from PeerDb", tostring(hear(BASE)))
        deadline = time_global() + 20000
        while want and own_totals()[1] ~= want[1] and time_global() < deadline do t.wait(0.5) end
        t.wait(2)
        lines = log_lines(t)
        local cleared = first_after(lines, hold_on, "[xrRazom][credit] progress latch cleared (LOAD_LEVEL)")
        local restored = first_after(lines, released or hold_on, "[xrRazom][credit] progress latch set (PEER_STATS restore)")
        local replayed = restored and first_after(lines, restored, "[xrRazom][credit] replayed ")
        check(cleared ~= nil, "LOAD_LEVEL cleared the progress latch", "no latch-cleared line")
        check(restored ~= nil, "the restore set the latch on Jupiter", "no latch-set line")
        for _, name in ipairs({ "Q_REWARD", "STAT_INC", "MONEY_XFER", "ACHV_EARN" }) do
            local parked = count_between(lines, cleared or hold_on, replayed or restored, "[xrRazom][credit] parked " .. name .. " ")
            check(parked == 1, name .. " parked once before the replay", parked .. " park line(s)")
        end
        local parked_all = count_between(lines, cleared or hold_on, replayed or restored, "[xrRazom][credit] parked ")
        local replay_count = replayed and tonumber(lines[replayed]:match("replayed (%d+) parked credits"))
        check(replay_count ~= nil and replay_count == parked_all, "every parked credit replayed in one pass",
              string.format("replayed %s of %d parked", tostring(replay_count), parked_all))
        local reward = restored and first_after(lines, restored, "OnQuestReward task=" .. REWARD_TASK)
        check(reward ~= nil and replayed ~= nil and reward < replayed, "the reward applied in the replay",
              string.format("restore=%s reward=%s replay=%s", tostring(restored), tostring(reward), tostring(replayed)))
        check(count_between(lines, hold_on, nil, "OnQuestReward task=" .. REWARD_TASK) == 1, "the reward applied once")
        check(count_between(lines, hold_on, nil, "[xrRazom][money] received " .. TRANSFER .. " from 0") == 1,
              "the host's transfer received once")
        check(count_between(lines, hold_on, nil, "[xrRazom][achv] OnAchievementEarned applied: " .. ACHIEVEMENT) == 1,
              ACHIEVEMENT .. " earned once")
        check(game_statistics.has_actor_achievement(ACHIEVEMENT), ACHIEVEMENT .. " unlocked")

        local now = own_totals()
        if want then
            check(now[1] == want[1], "money: the Zaton value + reward + transfer + achievement",
                  string.format("%d, want %d", now[1], want[1]))
            check(now[2] == want[2], "rank: the Zaton value + the reward's + the stat's + the achievement's",
                  string.format("%d, want %d (%d + %d + %d + %d)", now[2], want[2], base[2], REWARD_RANK, STAT_RANK, earned_rank))
            check(now[3] == want[3], "reputation: the Zaton value + the stat's + the achievement's",
                  string.format("%d, want %d (%d + %d + %d)", now[3], want[3], base[3], STAT_REP, earned_rep))
            check(now[4] == want[4], STAT_KEY .. ": the Zaton count + 1", string.format("%d, want %d", now[4], want[4]))
        end
        deadline = time_global() + 20000
        while #base == 5 and count_item(REWARD_ITEM) < base[5] + 1 and time_global() < deadline do t.wait(0.5) end
        check(#base == 5 and count_item(REWARD_ITEM) == base[5] + 1, "the reward's " .. REWARD_ITEM .. " arrived once",
              tostring(base[5]) .. " -> " .. tostring(count_item(REWARD_ITEM)))

        for _, needle in ipairs({ "has no case on the", "Malformed message", "[xrRazom][SQD] unknown sub-action" }) do
            local hits = 0
            for i = hold_on + 1, #lines do
                if lines[i]:find(needle, 1, true) then hits = hits + 1 end
            end
            check(hits == 0, "no '" .. needle .. "' line since the hold", hits .. " line(s)")
        end

        players:SetPeerVar(TOTALS, stamped(table.concat(own_totals(), ",")))
        players:SetPeerVar(DONE, stamped(all_ok and "ok" or "fail"))
        t.wait(3)
    end,
}

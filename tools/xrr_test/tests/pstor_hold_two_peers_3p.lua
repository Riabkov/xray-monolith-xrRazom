-- Host + two peers (-Peer -Peer2 peer2), save "test_place": one peer's held join does not hold the other's
-- pstor reports, and each peer's keys stay in its own record.
-- The host gives a task with a host field in its pstor table; peer adds an own field to that table, and
-- each peer writes an own plain key. peer rejoins with its CLIENT_READY held on the host, so its task bulk
-- lands after its first update, while peer2 stays live and writes a new key twice. peer2's reports are
-- stored under peer2 inside the hold; a report from peer before its join would delete its own task key.
-- Judged from the host's log and from both records in the host's sidecar, parsed as XrrPeerDb::save
-- writes it, before and after.
local CTL  = "xrr_t_ph3_ctl"    -- host -> peer: "<run>:<seq>|<step>|<payload>"
local ACK  = "xrr_t_ph3_ack"    -- peer -> host: "<run>:<seq>|<reply>"
local ROLE = "xrr_t_ph3_role"   -- peer -> host: "<run>:<its -xrr_role>"
local KEYS = { CTL, ACK, ROLE }
local OWN  = { peer = "xrr_t_ph3_own_peer", peer2 = "xrr_t_ph3_own_peer2" }
local LIVE = "xrr_t_ph3_live_peer2"
local TID        = "simulation_task_1"
local GIVER      = "bar_dolg_general_petrenko_stalker"
local HOST_FIELD = "xrr_t_ph3_host"   -- host-owned field in pstor[TID]
local OWN_FIELD  = "xrr_t_ph3_task"   -- peer's own field in pstor[TID]
local SAVE_BEFORE = "xrr_test_ph3_before"
local SAVE_AFTER  = "xrr_test_ph3_after"
-- The cap is a backstop; the host releases the hold itself after HOLD_SEC.
local HOLD_FRAMES = 20000
local HOLD_SEC    = 20
local REPORT_SEC  = 12   -- past the peers' 5 s report period

local LEAVING  = "pstor_hold_two_peers_3p: leaving at step "
local HOLD_ON  = "[xrRazom][test] CLIENT_READY hold on"
local HELD     = "[xrRazom][test] CLIENT_READY from peer "
local HOLD_OFF = "[xrRazom][test] CLIENT_READY hold off"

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

-- Case-insensitive: the PeerDb record's nickname case varies between runs. Skips the test's own lines.
local function first_after(lines, from, ...)
    local needles = { ... }
    for i = (from or 0) + 1, #lines do
        local line = lines[i]:lower()
        local all = not line:find("[xrr_test]", 1, true)
        for _, needle in ipairs(needles) do
            if not line:find(needle:lower(), 1, true) then all = false break end
        end
        if all then return i end
    end
end

local function count_between(lines, from, to, ...)
    local count, at = 0, from
    while true do
        at = first_after(lines, at, ...)
        if not at or at >= to then return count end
        count = count + 1
    end
end

local function last_index(lines, needle)
    for i = #lines, 1, -1 do
        if lines[i]:find(needle, 1, true) then return i end
    end
end

local function same_nick(first, second)
    return first ~= nil and second ~= nil and first:lower() == second:lower()
end

local function avatar_of(nick)
    local players = XrrPlayers()
    for i = 1, players:GetPeerCount() do
        if same_nick(players:GetPeerNicknameAt(i), nick) then return level.object_by_id(players:GetPeerLocalIdAt(i)) end
    end
end

local function listed(nick)
    local players = XrrPlayers()
    for i = 1, players:GetPeerCount() do
        if same_nick(players:GetPeerNicknameAt(i), nick) then return true end
    end
    return false
end

-- Each record's pstor key names by lowercased nickname, in XrrPeerDb::save's field order.
local function sidecar_pstor(save)
    local file = io.open(getFS():update_path("$game_saves$", "") .. save .. ".xrr_peers", "rb")
    if not file then return nil, "no sidecar" end
    local data = file:read("*a")
    file:close()
    local pos = 1
    local function skip(bytes) pos = pos + bytes end
    local function u8() pos = pos + 1 return data:byte(pos - 1) end
    local function u16()
        local low, high = data:byte(pos, pos + 1)
        pos = pos + 2
        return low + high * 256
    end
    local function u32()
        local b1, b2, b3, b4 = data:byte(pos, pos + 3)
        pos = pos + 4
        return b1 + b2 * 256 + b3 * 65536 + b4 * 16777216
    end
    local function strz()
        local stop = data:find("\0", pos, true)
        if not stop then error("unterminated string at " .. pos) end
        local text = data:sub(pos, stop - 1)
        pos = stop + 1
        return text
    end
    local ok, result = pcall(function()
        skip(8)   -- magic, version
        local records = {}
        for _ = 1, u32() do
            local nick = strz()
            skip(8)
            for _ = 1, 6 do strz() end
            skip(2)
            strz()
            skip(12 + 4 * 5)
            for _ = 1, 4 do strz() end
            skip(1)
            for _ = 1, u16() do
                skip(4)
                strz()
                skip(13)
                for _ = 1, u8() do strz() end
                if u8() ~= 0 then skip(u16()) end
                skip(4)
                strz()
            end
            skip(8)
            skip(u16() * 5)
            skip(u16() * 6)
            for _ = 1, 3 do strz() end
            for _ = 1, u16() do strz() strz() end
            local keys = {}
            for _ = 1, u16() do
                local key = strz()
                local length = u16()
                keys[key] = data:sub(pos, pos + length - 1)
                skip(length)
            end
            for _ = 1, u16() do
                strz()
                skip(u16())
            end
            skip(18)
            if nick == "" or pos > #data + 1 then error("record parse ran off at " .. pos) end
            records[nick:lower()] = keys
        end
        return records
    end)
    if not ok then return nil, tostring(result) end
    return result
end

-- What one record holds of the test's keys; the task fields are found inside pstor[TID]'s value bytes.
local function facts(records, nick)
    local keys = records[nick:lower()] or {}
    local task_value = keys[TID] or ""
    return {
        own_peer   = keys[OWN.peer] ~= nil,
        own_peer2  = keys[OWN.peer2] ~= nil,
        live_peer2 = keys[LIVE] ~= nil,
        task_own   = task_value:find(OWN_FIELD, 1, true) ~= nil,
        task_host  = task_value:find(HOST_FIELD, 1, true) ~= nil,
    }
end

local function describe(records, who)
    local parts = {}
    for _, role in ipairs({ "peer", "peer2" }) do
        local fact = facts(records, who[role].nick)
        parts[#parts + 1] = string.format("%s: own_peer=%s own_peer2=%s live_peer2=%s task_own=%s task_host=%s", role,
            tostring(fact.own_peer), tostring(fact.own_peer2), tostring(fact.live_peer2), tostring(fact.task_own),
            tostring(fact.task_host))
    end
    return table.concat(parts, "; ")
end

local function task_table()
    local value = load_var(db.actor, TID)
    return type(value) == "table" and value or {}
end

-- Peer steps
local handlers = {}

function handlers.own(t, ctx)
    save_var(db.actor, OWN[ctx.me], "o")
    if ctx.me == "peer" then
        -- The host's field reaches a peer only with a task bulk, so only the task is awaited.
        t.wait_until(function() return task_manager.get_task_manager().task_info[TID] ~= nil end, 60,
                     "the host's task here")
        local value = task_table()
        value[OWN_FIELD] = "o"
        save_var(db.actor, TID, value)
    end
    return "ok"
end

function handlers.live(t, ctx, payload)
    save_var(db.actor, LIVE, payload)
    return "ok"
end

function handlers.leave(t, ctx, payload, seq)
    t.log(LEAVING .. seq)
    XrrNet():EndSession()
    t.cmd("disconnect")
    t.wait(1e6)   -- this VM dies; the runner reconnects from the menu
end

function handlers.rejoined(t, ctx) return ctx.rejoin_verdict or "not rejoined" end

function handlers.clean(t, ctx)
    save_var(db.actor, OWN[ctx.me], nil)
    save_var(db.actor, LIVE, nil)
    local value = task_table()
    if value[OWN_FIELD] then
        value[OWN_FIELD] = nil
        save_var(db.actor, TID, value)
    end
    t.wait(REPORT_SEC)   -- the deletes reach the host before the test ends
    return "ok"
end

function handlers.finish() return "ok" end

local function peer_loop(t, ctx, after_seq)
    local players = XrrPlayers()
    local last = after_seq
    while true do
        local seq, name, payload
        t.wait_until(function()
            local seen, step, text = (unstamp(players:GetPeerVar(CTL)) or ""):match("^(%d+)|([^|]*)|(.*)$")
            if seen and tonumber(seen) > last then seq, name, payload = tonumber(seen), step, text end
            return seq ~= nil
        end, 400, "the host's next step")
        last = seq
        local handler = handlers[name]
        if not handler then t.fail("unknown step " .. tostring(name)) end
        players:SetPeerVar(ACK, stamped(seq .. "|" .. handler(t, ctx, payload, seq)))
        if name == "finish" then
            t.wait(6)
            return
        end
    end
end

-- peer after its rejoin: the restore came back, and no report ran before the join completed.
local function judge_rejoin(t, ctx, from)
    local lines
    t.wait_until(function()
        lines = log_lines(t)
        return first_after(lines, from, "[xrRazom] JOIN_PRE_COMPLETE received") ~= nil
    end, 180, "the rejoin's JOIN_PRE_COMPLETE")
    lines = log_lines(t)
    local live    = first_after(lines, from, "[xrRazom] set_game_loaded(true)  was=false")
    local restore = first_after(lines, from, "[xrRazom][PeerPstor] restore: applied ")
    local joined  = first_after(lines, from, "[xrRazom] JOIN_PRE_COMPLETE received")
    local early   = first_after(lines, from, "[xrRazom][PeerPstor] report(")
    local applied = restore and tonumber(lines[restore]:match("restore: applied (%d+) keys")) or 0
    t.log("pstor_hold_two_peers_3p: rejoin: " .. (live and lines[live] or "never live") .. " || "
          .. (restore and lines[restore] or "no restore") .. " || " .. lines[joined] .. " || "
          .. (early and lines[early] or "no report"))
    local quiet = live ~= nil and live < joined and not (early and early < joined)
    -- The bulk can land a frame after JOIN_PRE_COMPLETE's line.
    t.wait_until(function() return task_table()[HOST_FIELD] ~= nil end, 30, "the host's task field after the join")
    return string.format("live_before_join=%s quiet=%s applied=%d own=%s task_own=%s task_host=%s",
                         tostring(live ~= nil and live < joined), tostring(quiet), applied,
                         tostring(load_var(db.actor, OWN[ctx.me]) == "o"), tostring(task_table()[OWN_FIELD] == "o"),
                         tostring(task_table()[HOST_FIELD] == "h"))
end

local function parse(reply)
    local out = {}
    for key, value in (reply or ""):gmatch("([%w_]+)=([%w_]+)") do out[key] = tonumber(value) or value end
    return out
end

return {
    save         = "test_place",
    timeout      = 900,
    join_timeout = 600,
    reloads      = true,

    host = function(t)
        local peers = tonumber(cli_arg("xrr_peers"))
        if peers ~= 2 then t.fail("needs two peers (-Peer -Peer2 peer2), launched with " .. tostring(peers)) end
        local players = XrrPlayers()
        local who, seq = {}, 0

        t.wait_until(function()
            for i = 1, players:GetPeerCount() do
                local nick = players:GetPeerNicknameAt(i)
                local role = unstamp(players:GetPeerVarOf(nick, ROLE))
                if role == "peer" or role == "peer2" then who[role] = { nick = nick, netid = players:GetPeerNetidAt(i) } end
            end
            return who.peer ~= nil and who.peer2 ~= nil
        end, 120, "both peers to name their role")
        t.wait_until(function() return avatar_of(who.peer.nick) and avatar_of(who.peer2.nick) end, 90, "both avatars")
        t.log(string.format("roles: peer=%s (%s) peer2=%s (%s)", who.peer.nick, who.peer.netid,
                            who.peer2.nick, who.peer2.netid))

        local function send(role, step, payload)
            players:SetPeerVarOf(who[role].nick, CTL, stamped(seq .. "|" .. step .. "|" .. (payload or "")))
        end
        local function reply_of(role, at, what)
            local reply
            t.wait_until(function()
                local seen, text = (unstamp(players:GetPeerVarOf(who[role].nick, ACK)) or ""):match("^(%d+)|(.*)$")
                if seen and tonumber(seen) == at then reply = text end
                return reply ~= nil
            end, 240, role .. "'s " .. what)
            return reply
        end
        local function ask(roles, step, payload)
            seq = seq + 1
            for _, role in ipairs(roles) do send(role, step, payload) end
            local replies = {}
            for _, role in ipairs(roles) do replies[role] = reply_of(role, seq, step) end
            return replies
        end
        local BOTH = { "peer", "peer2" }
        local cleaned = false
        local tm = task_manager.get_task_manager()
        t.defer(function()
            t.cmd("xrr_test_hold_client_ready 0")
            if tm.task_info[TID] and db.actor:get_task(TID, true) then tm:set_task_cancelled(TID) end
            save_var(db.actor, TID, nil)
            save_var(db.actor, TID .. "_fetch", nil)
            save_var(db.actor, TID .. "_fetch_count", nil)
            if not cleaned then
                seq = seq + 1
                for _, role in ipairs(BOTH) do send(role, "clean") end
            end
            for _, role in ipairs(BOTH) do
                for _, key in ipairs({ ACK, ROLE }) do players:SetPeerVarOf(who[role].nick, key, "") end
            end
        end)

        local function stored_needle(role) return "[xrRazom][PeerPstor] " .. who[role].nick .. ": stored " end

        -- An item nobody holds 99 of keeps a fetch task open.
        if tm.task_info[TID] then t.fail("the save already holds " .. TID .. ": give_task would skip it") end
        local giver = get_story_object_id(GIVER)
        if not giver then t.fail("no " .. GIVER .. " in this save") end
        save_var(db.actor, TID .. "_fetch", "af_fire")
        save_var(db.actor, TID .. "_fetch_count", 99)
        tm:give_task(TID, giver)
        t.wait_until(function() return tm.task_info[TID] ~= nil end, 10, "the task given on the host")
        -- After the give, so its setup cannot replace the table.
        local value = task_table()
        value[HOST_FIELD] = "h"
        save_var(db.actor, TID, value)

        ask(BOTH, "own")
        t.wait(REPORT_SEC)
        t.cmd("save " .. SAVE_BEFORE)
        local before, why = sidecar_pstor(SAVE_BEFORE)
        if not before then t.fail("the " .. SAVE_BEFORE .. " sidecar did not parse: " .. why) end
        t.log("pstor_hold_two_peers_3p: before " .. describe(before, who))
        local p_fact, q_fact = facts(before, who.peer.nick), facts(before, who.peer2.nick)
        if not (p_fact.own_peer and not p_fact.own_peer2 and p_fact.task_own and not p_fact.task_host
                and q_fact.own_peer2 and not q_fact.own_peer and not q_fact.task_own and not q_fact.task_host) then
            t.fail("precondition: each record holds its own keys only before the rejoin: " .. describe(before, who))
        end
        t.check(true, "before: each record holds its own keys only, peer's task field included")

        local mark = #log_lines(t)
        t.cmd("xrr_test_hold_client_ready " .. HOLD_FRAMES)
        t.wait_until(function() return first_after(log_lines(t), mark, HOLD_ON) ~= nil end, 10,
                     "the CLIENT_READY hold (is the hook registered?)")
        seq = seq + 1
        send("peer", "leave")
        t.wait_until(function() return not listed(who.peer.nick) end, 120, "peer to leave")
        -- Stored, not pushed: the rejoin must not run the leave again.
        players:SetPeerVarOf(who.peer.nick, CTL, "")

        local lines, held
        t.wait_until(function()
            lines = log_lines(t)
            held = first_after(lines, mark, HELD .. who.peer.netid .. " held until frame ")
            return held ~= nil
        end, 300, "peer's rejoin CLIENT_READY held")
        local held_at = time_global()
        local other_held = first_after(lines, mark, HELD .. who.peer2.netid .. " ") ~= nil
        t.check(avatar_of(who.peer2.nick) ~= nil and not other_held, "peer2 stayed Ready through peer's held join",
                "peer2's CLIENT_READY held=" .. tostring(other_held))

        -- Two edits inside the hold, each to be stored under peer2 before the next.
        local last_stored = held
        for edit = 1, 2 do
            ask({ "peer2" }, "live", tostring(edit))
            local at
            t.wait_until(function()
                lines = log_lines(t)
                at = first_after(lines, last_stored, stored_needle("peer2"))
                return at ~= nil
            end, REPORT_SEC + 5, "peer2's report of edit " .. edit .. " stored on the host")
            last_stored = at
        end
        local inside = time_global() - held_at
        if inside < HOLD_SEC * 1000 then t.wait((HOLD_SEC * 1000 - inside) / 1000) end
        t.cmd("xrr_test_hold_client_ready 0")
        t.wait_until(function() return avatar_of(who.peer.nick) ~= nil end, 180, "peer's avatar after the release")

        lines = log_lines(t)
        local released = first_after(lines, held, HOLD_OFF)
        local restore = first_after(lines, mark, "[xrRazom][PeerPstor] restore ", " " .. who.peer.nick .. ": ")
        t.check(released ~= nil and last_stored < released, "peer2's reports were stored inside peer's hold",
                string.format("held=%s last peer2 store=%s released=%s", tostring(held), tostring(last_stored),
                              tostring(released)))
        local peer2_stores = released and count_between(lines, held, released, stored_needle("peer2")) or 0
        t.check(peer2_stores >= 2, "both of peer2's edits were stored inside the hold", tostring(peer2_stores))
        local peer_stores = (restore and released) and count_between(lines, restore, released, stored_needle("peer")) or -1
        t.check(restore ~= nil and restore < held and peer_stores == 0,
                "host: nothing stored under peer between its restore and the release",
                string.format("restore=%s held=%s stores=%d", tostring(restore), tostring(held), peer_stores))

        local verdict = ask({ "peer" }, "rejoined").peer
        t.log("pstor_hold_two_peers_3p: peer " .. verdict)
        local peer_side = parse(verdict)
        t.check(peer_side.live_before_join == "true" and peer_side.quiet == "true",
                "peer: no pstor report between its first update and its join's completion", verdict)
        t.check((peer_side.applied or 0) >= 2 and peer_side.own == "true" and peer_side.task_own == "true",
                "peer: its own key and task field came back with the restore", verdict)
        t.check(peer_side.task_host == "true", "peer: the host's task field arrived with the join", verdict)

        t.wait(REPORT_SEC)
        t.cmd("save " .. SAVE_AFTER)
        local after
        after, why = sidecar_pstor(SAVE_AFTER)
        if not after then t.fail("the " .. SAVE_AFTER .. " sidecar did not parse: " .. why) end
        local detail = describe(after, who)
        t.log("pstor_hold_two_peers_3p: after " .. detail)
        p_fact, q_fact = facts(after, who.peer.nick), facts(after, who.peer2.nick)
        t.check(p_fact.own_peer and p_fact.task_own, "after: peer's record keeps its own key and task field", detail)
        t.check(not p_fact.task_host, "after: the host's task field is not stored as peer's own", detail)
        t.check(not p_fact.own_peer2 and not p_fact.live_peer2, "after: peer's record holds none of peer2's keys", detail)
        t.check(q_fact.own_peer2 and q_fact.live_peer2, "after: peer2's record holds its own and its live key", detail)
        t.check(not q_fact.own_peer and not q_fact.task_own and not q_fact.task_host,
                "after: peer2's record holds none of peer's keys and no task fields", detail)

        ask(BOTH, "clean")
        cleaned = true
        ask(BOTH, "finish")
    end,

    peer = function(t)
        local players = XrrPlayers()
        local me = cli_arg("xrr_role")
        if me ~= "peer" and me ~= "peer2" then t.fail("run as peer or peer2, not " .. tostring(me)) end
        local ctx = { me = me }
        local lines = log_lines(t)
        local left = last_index(lines, LEAVING)
        if left then
            ctx.rejoin_verdict = judge_rejoin(t, ctx, left)
            return peer_loop(t, ctx, tonumber(lines[left]:match("leaving at step (%d+)")))
        end
        players:SetPeerVar(ROLE, stamped(me))
        peer_loop(t, ctx, 0)
    end,
}

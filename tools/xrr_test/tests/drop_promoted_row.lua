-- Host + peer: a drop the host promotes (an item its avatar never held: a bolt) leaves the host's
-- record at once. The peer mints a bolt, whose ADD is recorded but never promoted, then fails every
-- ITEM_INTENT behind its DROP (xrr_test_fail_send), so the REMOVE that used to erase the row never
-- leaves it, as when the link is lost there. The record is read from a save's sidecar, before
-- (control: the row is there) and after (it is gone, and the bolt is on the host's ground).
local STEP = "xrr_t_dpr_step"   -- host -> peer: "<run>:<seq>|<step>"
local DONE = "xrr_t_dpr_done"   -- peer -> host: "<run>:<seq>|<result>"
local SAVE = "xrr_t_drop_row"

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

local function count_after(lines, from, needle)
    local count = 0
    for i = from + 1, #lines do
        if lines[i]:find(needle, 1, true) and not lines[i]:find("[xrr_test]", 1, true) then count = count + 1 end
    end
    return count
end

local function peer_slot()
    local players = XrrPlayers()
    for i = 1, players:GetPeerCount() do
        if not players:IsPeerHostAt(i) then return players:GetPeerNicknameAt(i), players:GetPeerLocalIdAt(i) end
    end
end

local function held_by_actor(id)
    local object = id and level.object_by_id(id)
    local parent = object and object:parent()
    return parent ~= nil and parent:id() == db.actor:id()
end

local function on_ground(id)
    local object = id and level.object_by_id(id)
    return object ~= nil and object:parent() == nil and object:section() == "bolt"
end

-- The item rows of `nick` in a host save's .xrr_peers sidecar, walked in XrrPeerDb::save's order.
local SIDECAR_VERSION = 20
local function sidecar_items(save, nick)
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
            local record_nick, items = text(), {}
            skip(8)
            for _ = 1, 6 do text() end
            skip(2)
            text()
            skip(32)
            for _ = 1, 4 do text() end
            skip(1)
            for _ = 1, uint(2) do
                local id = uint(4)
                items[id] = text()
                skip(13)
                for _ = 1, uint(1) do text() end
                if uint(1) ~= 0 then skip(uint(2)) end
                skip(4)
                text()
            end
            if record_nick:lower() == nick:lower() then return items end
            skip(8)
            skip(uint(2) * 5)
            skip(uint(2) * 6)
            for _ = 1, 3 do text() end
            for _ = 1, uint(2) do text() text() end
            for _ = 1, 2 do
                for _ = 1, uint(2) do text() skip(uint(2)) end
            end
            skip(18)
        end
        return nil, "no record for " .. nick
    end
    local ok, items, why = pcall(walk)
    if not ok then return nil, "unreadable sidecar: " .. tostring(items) end
    return items, why
end

local function recorded_items(t, nick)
    local mark = #log_lines(t)
    t.cmd("save " .. SAVE)
    t.wait_until(function() return count_after(log_lines(t), mark, SAVE .. ".xrr_peers") > 0 end, 30, "the sidecar of " .. SAVE)
    local items, why = sidecar_items(SAVE, nick)
    if not items then t.fail(why) end
    return items
end

return {
    save    = "test_place",
    timeout = 300,

    host = function(t)
        local players = XrrPlayers()
        local nick, avatar, bolt
        t.wait_until(function()
            nick, avatar = peer_slot()
            return nick and nick ~= "" and avatar and level.object_by_id(avatar)
        end, 120, "the peer's avatar")
        t.defer(function()
            if on_ground(bolt) then xrr_release_entity(bolt) end
            for _, key in ipairs({ STEP, DONE }) do players:SetPeerVarOf(nick, key, "") end
        end)
        local seq = 0
        local function ask(step)
            seq = seq + 1
            players:SetPeerVarOf(nick, STEP, stamped(seq .. "|" .. step))
            local result
            t.wait_until(function()
                local seen, body = (unstamp(players:GetPeerVarOf(nick, DONE)) or ""):match("^(%d+)|(.*)$")
                if seen and tonumber(seen) == seq then result = body end
                return result ~= nil
            end, 60, "the peer's " .. step)
            return result
        end

        bolt = tonumber(ask("mint"))
        if not bolt then t.fail("the peer minted no bolt") end
        t.wait(3)   -- its ADD
        t.check(recorded_items(t, nick)[bolt] == "bolt", "control: the bolt's ADD is in the record")
        local se = alife_object(bolt)
        t.check(not (se and se.parent_id == avatar), "control: the avatar does not hold it", tostring(se and se.parent_id))

        local mark = #log_lines(t)
        local result = ask("drop")
        t.check(result == "ok", "the peer's DROP went out and its REMOVE was failed", result)
        t.wait_until(function() return on_ground(bolt) end, 15, "the bolt on the host's ground")
        local lines = log_lines(t)
        t.check(count_after(lines, mark, "promoted leased id " .. bolt .. " (bolt)") > 0
                or count_after(lines, mark, "promote: id " .. bolt .. " (bolt) in no lease record but free — adopted") > 0,
                "the drop took the promote arm")
        t.check(recorded_items(t, nick)[bolt] == nil, "the record lost the bolt with no REMOVE")
        ask("finish")
    end,

    peer = function(t)
        local players = XrrPlayers()
        local bolt
        t.defer(function() t.cmd("xrr_test_fail_send off") end)

        local function step(name)
            if name == "mint" then
                -- alife_create_item returns alife_object(id), nil for a bolt, which has no registry row.
                bolt = xrr_spawn_actor_item("bolt")
                if bolt == -1 then return "xrr_spawn_actor_item refused the bolt" end
                local limit = time_global() + 10000
                while not held_by_actor(bolt) and time_global() < limit do t.wait(0.2) end
                return held_by_actor(bolt) and tostring(bolt) or ("bolt " .. bolt .. " never held")
            end
            if name == "drop" then
                local mark = #log_lines(t)
                t.cmd("xrr_test_fail_send ITEM_INTENT 1000 1 any")
                db.actor:drop_item(level.object_by_id(bolt))
                local limit = time_global() + 10000
                while not on_ground(bolt) and time_global() < limit do t.wait(0.2) end
                t.wait(2)
                t.cmd("xrr_test_fail_send off")
                local lines = log_lines(t)
                if count_after(lines, mark, "[xrRazom][route] DROP sent: bolt(" .. bolt .. ")") ~= 1 then return "the DROP was not sent" end
                if count_after(lines, mark, "[xrRazom][test] send of ITEM_INTENT failed by test") == 0 then return "no REMOVE was failed" end
                return on_ground(bolt) and "ok" or "the bolt is not on our ground"
            end
            return name == "finish" and "ok" or ("unknown step " .. name)
        end

        local last = 0
        while true do
            local seq, name
            t.wait_until(function()
                local seen, body = (unstamp(players:GetPeerVar(STEP)) or ""):match("^(%d+)|(.*)$")
                if seen and tonumber(seen) > last then seq, name = tonumber(seen), body end
                return seq ~= nil
            end, 120, "the host's next step")
            last = seq
            players:SetPeerVar(DONE, stamped(seq .. "|" .. step(name)))
            if name == "finish" then
                t.wait(3)
                return
            end
        end
    end,
}

-- Host + peer: the paths that moved from Lua into C++, each driven end to end.
--   emission  the joiner's surge / psi schedule equals the host's (EMISSION_SYNC_WITH)
--   campfire  a host toggle reaches the peer; a peer SendInteract reaches the host
--   backpack  a peer that picks up a player stash gets its backpack item back
--   use       a peer's use intent runs the host's handler (no Lua host gate left)
--   retry     the peer's zone-layer retry is throttled, not per frame
local GO  = "xrr_t_lc1_go"    -- host -> peer: "<phase>|<payload>"
local ACK = "xrr_t_lc1_ack"   -- peer -> host: "<phase>|ok" or "<phase>|<what failed>"
local VERB = "xrr_t:lc1_ping"

local function guest_nick()
    local players = XrrPlayers()
    for i = 1, players:GetPeerCount() do
        if not players:IsPeerHostAt(i) then return players:GetPeerNicknameAt(i) end
    end
end

local function campfire(id)
    local obj = level.object_by_id(id)
    return obj and obj:get_campfire()
end

local function item_count(sec)
    local count = 0
    db.actor:iterate_inventory(function(_, item)
        if item:section() == sec then count = count + 1 end
    end, db.actor)
    return count
end

-- flush() only asks the logger thread; the wait lets it write before the read. The
-- file is named for the Windows user at startup; user_name() can change later.
local function pending_lines(t)
    flush()
    t.wait(1)
    local file = io.open(getFS():update_path("$logs$", "xray_" .. (os.getenv("USERNAME") or user_name()) .. ".log"), "r")
    if not file then return 0 end
    local count = 0
    for line in file:lines() do
        if line:find("PEER zone layers pending", 1, true) then count = count + 1 end
    end
    file:close()
    return count
end

local function schedule()
    local surge = surge_manager.get_surge_manager()
    local psi_storm = psi_storm_manager and psi_storm_manager.get_psi_storm_manager()
    return tostring(surge and surge._delta) .. "/" .. tostring(psi_storm and psi_storm._delta)
end

return {
    save    = "29",
    timeout = 300,

    host = function(t)
        local players = XrrPlayers()
        local nick
        t.wait_until(function()
            nick = guest_nick()
            return nick and nick ~= ""
        end, 90, "the peer's nick")
        local function say(phase, payload) players:SetPeerVarOf(nick, GO, phase .. "|" .. (payload or "")) end
        local function acked(phase)
            local answer
            t.wait_until(function()
                answer = players:GetPeerVarOf(nick, ACK)
                return answer:find("^" .. phase .. "|") ~= nil
            end, 60, "the peer's " .. phase)
            local verdict = answer:sub(#phase + 2)
            t.check(verdict == "ok", "peer: " .. phase, verdict)
        end

        t.check(not schedule():find("nil", 1, true), "host has both emission schedules", schedule())
        say("emission", schedule())
        acked("emission")

        local cf_id
        for id, binder in pairs(bind_campfire.campfires_all) do
            if binder and binder.campfire and level.object_by_id(id) then cf_id = id break end
        end
        if not cf_id then
            t.log("no online campfire on this level — campfire phase skipped")
        else
            local cf = campfire(cf_id)
            local was_on = cf:is_on()
            if was_on then cf:turn_off() else cf:turn_on() end
            say("campfire", cf_id .. "|" .. tostring(not was_on))
            acked("campfire")
            t.wait_until(function() return cf:is_on() == was_on end, 15, "the peer's campfire toggle on the host")
            t.check(cf:is_on() == was_on, "a peer SendInteract toggled the host's campfire")
        end

        local se = alife_create("inv_backpack", db.actor:position(),
                                db.actor:level_vertex_id(), db.actor:game_vertex_id())
        if not se then return t.fail("inv_backpack create returned nil") end
        local box = se.id
        t.wait_until(function() return level.object_by_id(box) ~= nil end, 15, "the stash online")
        local m_data = alife_storage_manager.get_state()
        m_data.player_created_stashes = m_data.player_created_stashes or {}
        m_data.player_created_stashes[box] = "itm_backpack"
        level.map_add_object_spot_ser(box, "treasure", "xrr_test stash")
        say("backpack", tostring(box))
        acked("backpack")
        local deadline = time_global() + 10000
        while alife_object(box) and time_global() < deadline do t.wait(0.5) end
        t.check(alife_object(box) == nil, "host released the picked-up stash")
        if alife_object(box) then
            m_data.player_created_stashes[box] = nil
            alife_release_id(box)
        end

        local pinged
        xrr_use_intent.register(VERB, function(_, state) pinged = state end)
        say("use", "")
        acked("use")
        t.wait_until(function() return pinged ~= nil end, 15, "the peer's use intent")
        t.check(pinged == 1, "host ran the use-intent handler", tostring(pinged))

        say("end", "")
        t.peers_done()
        players:SetPeerVarOf(nick, GO, "")
        players:SetPeerVarOf(nick, ACK, "")
    end,

    peer = function(t)
        local players = XrrPlayers()
        local function wait_go(phase)
            local payload
            t.wait_until(function()
                payload = players:GetPeerVar(GO):match("^" .. phase .. "|(.*)$")
                return payload ~= nil
            end, 120, "the host's " .. phase)
            return payload
        end
        local function ack(phase, ok, detail)
            t.check(ok, phase, detail)
            players:SetPeerVar(ACK, phase .. "|" .. (ok and "ok" or tostring(detail)))
        end

        local host_sched = wait_go("emission")
        ack("emission", schedule() == host_sched and not host_sched:find("nil", 1, true),
            schedule() .. " vs host " .. host_sched)

        -- The host skips the campfire phase on a level without one.
        local cf_payload
        t.wait_until(function()
            cf_payload = players:GetPeerVar(GO):match("^campfire|(.*)$")
            return cf_payload ~= nil or players:GetPeerVar(GO):match("^backpack|") ~= nil
        end, 120, "the host's campfire or backpack")
        if cf_payload then
            local id, want = cf_payload:match("^(%d+)|(%a+)$")
            id, want = tonumber(id), want == "true"
            local deadline = time_global() + 15000
            while not (campfire(id) and campfire(id):is_on() == want) and time_global() < deadline do
                t.wait(0.5)
            end
            local cf = campfire(id)
            local ok = cf ~= nil and cf:is_on() == want
            if ok then XrrWorld():SendInteract(id, 0, not want) end
            ack("campfire", ok, "campfire " .. id .. " is_on=" .. tostring(cf and cf:is_on()))
        end

        local box = tonumber(wait_go("backpack"))
        t.wait_until(function()
            return level.object_by_id(box) ~= nil and level.map_has_object_spot(box, "treasure") ~= 0
        end, 30, "the stash and its spot")
        local before = item_count("itm_backpack")
        level.map_remove_object_spot(box, "treasure")
        local deadline = time_global() + 15000
        while item_count("itm_backpack") == before and time_global() < deadline do t.wait(0.5) end
        local after = item_count("itm_backpack")
        ack("backpack", after == before + 1, string.format("itm_backpack %d -> %d", before, after))

        wait_go("use")
        XrrWorld():SendUseIntent(VERB, 0, 1, "")
        players:SetPeerVar(ACK, "use|ok")

        wait_go("end")
        players:SetPeerVar(ACK, "")

        -- A layer for a zone this world lacks stays queued; its retry runs every 2 s,
        -- not every frame. The queue's own TTL drops the entry after 120 s.
        local before = pending_lines(t)
        OnAnomalyZoneLayer(65000, 1)
        t.wait(10)
        local count = pending_lines(t) - before
        t.check(count >= 3 and count <= 7, "zone-layer retry runs on a 2 s cadence", count .. " retries in 10 s")
    end,
}

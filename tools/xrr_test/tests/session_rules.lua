-- Host + peer: the peer reads the host's session rules off the overlay, not its own
-- console variables; while the host's sync teleport is off a peer's request moves the
-- requester alone, and an accepted one is gated on the host's radius, not the peer's.
local PHASE = "xrr_test_rules_phase"   -- host -> peer: "1|<ff>|<save_load>", "2", "end"
local ACK   = "xrr_test_rules_ack"     -- peer -> host: the phase it finished
local RADIUS_OFF = 135                 -- distinctive, so the overlay read is unambiguous
local RADIUS_ON  = 3                   -- the peer stands farther off than this
local TP_NO_DIR  = 1.0e10

local function onoff(enabled) return enabled and "on" or "off" end

local function own_rules()
    return get_console_cmd(1, "xrr_sync_teleport") and true or false,
           tonumber(get_console_cmd(0, "xrr_teleport_radius"))
end

local function set_rules(t, sync, radius)
    t.cmd("xrr_sync_teleport " .. onoff(sync))
    t.cmd("xrr_teleport_radius " .. radius)
end

-- What Options → Apply fires; the authority flushes the overlay delta 250 ms later.
local function push_rules()
    SendScriptCallback("on_option_change")
end

-- Teleports the engine let through its level / radius / dedup gate, as logged so far.
-- flush() only asks the logger thread; the wait lets it write before the read. The
-- file is named for the Windows user at startup; user_name() can change later.
local function applied_count(t)
    flush()
    t.wait(1)
    local file = io.open(getFS():update_path("$logs$", "xray_" .. (os.getenv("USERNAME") or user_name()) .. ".log"), "r")
    if not file then return 0 end
    local count = 0
    for line in file:lines() do
        if line:find("[xrRazom][tp] applied", 1, true) then count = count + 1 end
    end
    file:close()
    return count
end

-- The roster calls are 1-based.
local function guest_nick()
    local players = XrrPlayers()
    for i = 1, players:GetPeerCount() do
        if not players:IsPeerHostAt(i) then return players:GetPeerNicknameAt(i) end
    end
end

local function host_avatar()
    local players = XrrPlayers()
    for i = 1, players:GetPeerCount() do
        if players:IsPeerHostAt(i) then return level.object_by_id(players:GetPeerLocalIdAt(i)) end
    end
end

-- Restores this machine's own variables even when a check aborts.
local function guarded(body, restore)
    local ok, err = pcall(body)
    restore()
    if not ok then error(err, 0) end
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

        local saved_sync, saved_radius = own_rules()
        local base = applied_count(t)

        guarded(function()
            set_rules(t, false, RADIUS_OFF)
            push_rules()
            local before = vector():set(db.actor:position())
            players:SetPeerVarOf(nick, PHASE, string.format("1|%s|%s",
                onoff(get_console_cmd(1, "xrr_friendly_fire")),
                onoff(get_console_cmd(1, "xrr_allow_peer_save_load"))))
            t.wait_until(function() return players:GetPeerVarOf(nick, ACK) == "1" end, 90, "the peer's phase 1")
            local applies = applied_count(t) - base
            t.check(applies == 0, "host stayed out of a request while its sync teleport is off",
                    applies .. " applies")
            local moved = db.actor:position():distance_to(before)
            t.check(moved < 0.5, "host did not move", string.format("moved %.2f m", moved))

            set_rules(t, true, RADIUS_ON)
            push_rules()
            players:SetPeerVarOf(nick, PHASE, "2")
            t.wait_until(function() return players:GetPeerVarOf(nick, ACK) == "2" end, 90, "the peer's phase 2")
            applies = applied_count(t) - base
            t.check(applies == 1, "host applied a request once its sync teleport is on",
                    applies .. " applies")
            players:SetPeerVarOf(nick, PHASE, "end")
        end, function()
            set_rules(t, saved_sync, saved_radius or 30)
            push_rules()
        end)
        -- Clearing PHASE earlier could overwrite "end" before the peer reads it.
        t.peers_done()
        players:SetPeerVarOf(nick, PHASE, "")
        players:SetPeerVarOf(nick, ACK, "")
    end,

    peer = function(t)
        local players = XrrPlayers()
        local rule = xrr_travel_settings_authority.session_rule
        local saved_sync, saved_radius = own_rules()
        local saved_ff = get_console_cmd(1, "xrr_friendly_fire")
        local saved_sl = get_console_cmd(1, "xrr_allow_peer_save_load")
        local base = applied_count(t)

        guarded(function()
            -- Contradicts the host on both rules: a gate on the peer's own values is caught.
            set_rules(t, true, 0)

            local ff, sl
            t.wait_until(function()
                ff, sl = players:GetPeerVar(PHASE):match("^1|(%a+)|(%a+)$")
                return ff ~= nil
            end, 90, "the host's phase 1")
            t.cmd("xrr_friendly_fire " .. (ff == "on" and "off" or "on"))
            t.cmd("xrr_allow_peer_save_load " .. (sl == "on" and "off" or "on"))
            t.wait_until(function() return rule("teleport_radius") == RADIUS_OFF end, 30,
                         "the host's teleport radius on the overlay")
            t.check(rule("sync_teleport") == false, "peer reads the host's sync teleport",
                    tostring(rule("sync_teleport")))
            t.check(onoff(rule("friendly_fire")) == ff, "peer reads the host's friendly fire",
                    onoff(rule("friendly_fire")) .. " vs " .. ff)
            t.check(onoff(rule("allow_peer_save_load")) == sl, "peer reads the host's peer save/load",
                    onoff(rule("allow_peer_save_load")) .. " vs " .. sl)

            local host
            t.wait_until(function()
                host = host_avatar()
                return host ~= nil
            end, 30, "the host's avatar")
            -- vertex_in_direction stops at the navmesh edge, so try until one lands clear.
            local dirs = {}
            for angle = 0, 315, 45 do dirs[#dirs + 1] = vector_rotate_y(vector():set(1, 0, 0), angle) end
            for _, step in ipairs({ 12, 25, 50 }) do
                for _, dir in ipairs(dirs) do
                    if db.actor:position():distance_to(host:position()) >= 8 then break end
                    local vertex = level.vertex_in_direction(host:level_vertex_id(), dir, step)
                    if level.vertex_position(vertex):distance_to(host:position()) >= 8 then
                        db.actor:set_actor_position(level.vertex_position(vertex))
                        t.wait(1)
                    end
                end
            end
            local dist = db.actor:position():distance_to(host:position())
            t.check(dist > 5 and dist < RADIUS_OFF, "peer stands clear of the host",
                    string.format("%.1f m", dist))

            local host_pos, here = host:position(), db.actor:position()
            players:SendTeleportRequest(here.x, here.y, here.z, TP_NO_DIR,
                                  host_pos.x, host_pos.y, host_pos.z, db.actor:game_vertex_id())
            t.wait(3)
            local applies = applied_count(t) - base
            t.check(applies == 1, "the requester alone moved while the host's sync teleport is off",
                    applies .. " applies")
            players:SetPeerVar(ACK, "1")

            t.wait_until(function() return players:GetPeerVar(PHASE) == "2" end, 90, "the host's phase 2")
            t.wait_until(function()
                return rule("sync_teleport") == true and rule("teleport_radius") == RADIUS_ON
            end, 30, "the host's phase 2 rules on the overlay")
            host_pos = host:position()
            players:SendTeleportRequest(host_pos.x, host_pos.y, host_pos.z, TP_NO_DIR, host_pos.x, host_pos.y, host_pos.z, db.actor:game_vertex_id())
            t.wait(3)
            applies = applied_count(t) - base
            t.check(applies == 1, "host's radius gated the echo, not the peer's own 0",
                    (applies - 1) .. " new applies")
            players:SetPeerVar(ACK, "2")
            t.wait_until(function() return players:GetPeerVar(PHASE) == "end" end, 90, "the host's end")
        end, function()
            set_rules(t, saved_sync, saved_radius or 30)
            t.cmd("xrr_friendly_fire " .. onoff(saved_ff))
            t.cmd("xrr_allow_peer_save_load " .. onoff(saved_sl))
        end)
        players:SetPeerVar(ACK, "")
    end,
}

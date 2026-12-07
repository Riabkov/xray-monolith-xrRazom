-- Run on the test_place save with one peer and without any NPC rescue add-on.
local phase = "xrr_test_scripted_rescue"
local name = "Test medic"

local function down(t, players)
    db.actor:set_health_ex(0.08)
    t.wait_until(function() return players:GetWoundedEpisode("local") ~= "" end, 10, "new local wound")
    return players:GetWoundedEpisode("local")
end

local function prepare(t)
    local god = get_console_cmd(1, "g_god")
    t.cmd("g_god off")
    t.defer(function()
        if db.actor:alive() then db.actor:set_health_ex(1) end
        t.cmd("g_god " .. (god and "on" or "off"))
    end)
    local history = {}
    local function revived(reason, section, rescuer)
        history[#history + 1] = { reason, section, rescuer }
    end
    RegisterScriptCallback("xrr_on_actor_revived", revived)
    t.defer(function() UnregisterScriptCallback("xrr_on_actor_revived", revived) end)
    return XrrPlayers(), history
end

local function check_revive(t, history, n)
    t.wait_until(function() return #history >= n end, 10, "revived callback")
    local event = history[n]
    t.check(#history == n and event[1] == 0 and event[2] == "" and event[3] == name,
        "exactly one native, medkit-free rescue per episode")
end

return {
    save = "test_place",
    timeout = 180,
    host = function(t)
        local players, events = prepare(t)
        local rescue = get_console_cmd(1, "xrr_rescue")
        t.cmd("xrr_rescue 1")
        t.defer(function() t.cmd("xrr_rescue " .. (rescue and "on" or "off")) end)
        t.clear_hostiles()
        local key, nick
        t.wait_until(function()
            if players:GetPeerCount() < 1 then return false end
            key, nick = players:GetPeerNetidAt(1), players:GetPeerNicknameAt(1)
            return key ~= "0" and nick ~= ""
        end, 60, "peer joined")
        t.defer(function() players:SetPeerVarOf(nick, phase, "") end)
        t.check(players:GetRescueHoldMs() > 0, "positive hold duration")
        local previous
        for n = 1, 2 do
            local token = down(t, players)
            players:SetPeerVarOf(nick, phase, tostring(n))
            local remote
            t.wait_until(function()
                remote = players:GetWoundedEpisode(key)
                return remote ~= "" and remote ~= previous
            end, 30, "peer down in a new episode")
            if previous then
                t.check(not players:RequestScriptedRescue(key, previous, name), "old peer episode refused")
            end
            t.check(players:RequestScriptedRescue(key, remote, name), "downed host can rescue the peer")
            t.check(players:RequestScriptedRescue("local", token, name), "host rescued")
            t.check(not players:RequestScriptedRescue("local", token, name), "duplicate host request refused")
            check_revive(t, events, n)
            t.wait_until(function() return players:GetWoundedEpisode(key) == "" end, 15, "peer exit replicated")
            previous = remote
        end
    end,
    peer = function(t)
        local players, events = prepare(t)
        for n = 1, 2 do
            t.wait_until(function() return players:GetPeerVar(phase) == tostring(n) end, 60, "host ready")
            local token = down(t, players)
            t.check(not players:RequestScriptedRescue("local", token, name), "peer cannot authorize a rescue")
            check_revive(t, events, n)
        end
    end,
}

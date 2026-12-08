-- Run alone with one peer and no rescue add-on. The peer quits while still wounded.
local spec = { save = "test_place", timeout = 120 }
local phase = "xrr_test_wounded_leave"

spec.host = function(t)
    local players = XrrPlayers()
    local id, nick = players:GetPeerNetidAt(1), players:GetPeerNicknameAt(1)
    local entered, exits, last_reason = false, 0, nil
    local function changed(netid, wounded, reason)
        if netid ~= id then return end
        if wounded then
            entered = true
        else
            exits = exits + 1
            last_reason = reason
        end
    end
    RegisterScriptCallback("xrr_on_player_wounded_changed", changed)
    t.defer(function() UnregisterScriptCallback("xrr_on_player_wounded_changed", changed) end)
    local rescue = get_console_cmd(1, "xrr_rescue")
    t.cmd("xrr_rescue 1")
    t.defer(function() t.cmd("xrr_rescue " .. (rescue and "on" or "off")) end)
    t.clear_hostiles()
    players:SetPeerVarOf(nick, phase, "down")
    t.wait_until(function() return entered and players:IsPeerWoundedAt(1) end, 30, "host observed the downed peer")
    players:SetPeerVarOf(nick, phase, "quit")
    t.wait_until(function() return players:GetPeerCount() == 0 end, 45, "peer disconnected")
    t.check(exits == 1 and last_reason == 3, "one state-dropped exit for the departing peer")
end

spec.peer = function(t)
    local players = XrrPlayers()
    t.wait_until(function() return players:GetPeerVar(phase) == "down" and players:RescueEnabled() end, 30, "host ready")
    local god = get_console_cmd(1, "g_god")
    t.cmd("g_god off")
    t.defer(function() t.cmd("g_god " .. (god and "on" or "off")) end)
    db.actor:set_health_ex(0.08)
    t.wait_until(function() return players:GetPeerVar(phase) == "quit" end, 30, "host authorized quit")
    t.check(players:IsLocalWounded(), "peer is still down when its run ends")
end

return spec

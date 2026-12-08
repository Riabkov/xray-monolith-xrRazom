-- Run on the test_place save with one peer and without any NPC rescue add-on.
local spec = { save = "test_place", timeout = 180 }
local phase = "xrr_test_scripted_rescue"
local name = "Test medic"

local function prepare(t)
    local god = get_console_cmd(1, "g_god")
    t.cmd("g_god off")
    t.defer(function()
        if spec.keep_open then return end -- the peer is exiting after its death
        if db.actor:alive() then db.actor:set_health_ex(1) end
        t.cmd("g_god " .. (god and "on" or "off"))
    end)
    local edges, revives = {}, {}
    local function changed(id, wounded, reason)
        local history = edges[id] or {}
        edges[id] = history
        history[#history + 1] = wounded and (reason == nil and "down" or "bad entry") or reason
    end
    local function revived(reason, section, rescuer)
        revives[#revives + 1] = { reason, section, rescuer }
    end
    RegisterScriptCallback("xrr_on_player_wounded_changed", changed)
    RegisterScriptCallback("xrr_on_actor_revived", revived)
    t.defer(function()
        if spec.keep_open then return end -- the dead peer still needs to report its local edge
        UnregisterScriptCallback("xrr_on_player_wounded_changed", changed)
        UnregisterScriptCallback("xrr_on_actor_revived", revived)
    end)
    return XrrPlayers(), edges, revives
end

local function down(t, players)
    db.actor:set_health_ex(0.08)
    t.wait_until(function() return players:IsLocalWounded() end, 10, "local player down")
end

local function check_round(t, edges, revives, me, other, round)
    local n = 2 * round
    t.wait_until(function()
        return edges[me] and #edges[me] >= n and edges[other] and #edges[other] >= n and #revives >= round
    end, 15, "local and remote rescue edges")
    for _, id in ipairs({ me, other }) do
        t.check(#edges[id] == n and edges[id][n-1] == "down" and edges[id][n] == 0,
            "one ENTER and one rescued EXIT for " .. id)
    end
    local e = revives[round]
    t.check(#revives == round and e[1] == 0 and e[2] == "" and e[3] == name, "one named medkit-free revive")
end

spec.host = function(t)
    local players, edges, revives = prepare(t)
    local rescue = get_console_cmd(1, "xrr_rescue")
    t.cmd("xrr_rescue 1")
    t.defer(function() t.cmd("xrr_rescue " .. (rescue and "on" or "off")) end)
    t.clear_hostiles()
    local key, nick
    t.wait_until(function()
        key, nick = players:GetPeerNetidAt(1), players:GetPeerNicknameAt(1)
        return nick ~= "" and key:match("^%d+$") and players:GetPeerVarOf(nick, phase .. "_ready") == "yes"
    end, 60, "peer listening")
    local me = XrrNet():GetMySNETID()
    t.defer(function()
        players:SetPeerVarOf(nick, phase, "")
        players:SetPeerVarOf(nick, phase .. "_ready", "")
    end)
    t.check(players:GetRescueHoldMs() > 0, "positive hold duration")
    for round = 1, 2 do
        down(t, players)
        players:SetPeerVarOf(nick, phase, me .. "/" .. round)
        t.wait_until(function()
            return edges[key] and edges[key][2*round-1] == "down" and players:IsPeerWoundedAt(1)
        end, 30, "peer down")
        t.check(players:RequestScriptedRescue(key, name), "host sent rescue to the peer")
        t.check(players:RequestScriptedRescue("local", name), "host rescued")
        t.check(not players:RequestScriptedRescue("local", name), "standing host refused")
        check_round(t, edges, revives, me, key, round)
        -- Do not start a new round until the peer has checked this one.
        t.wait_until(function() return players:GetPeerVarOf(nick, phase .. "_ready") == tostring(round) end, 15, "peer verified round")
    end
    players:SetPeerVarOf(nick, phase, "down")
    t.wait_until(function() return edges[key][5] == "down" and players:IsPeerWoundedAt(1) end, 30, "peer wounded before death")
    local avatar = players:PeerAvatarId(key)
    players:SetPeerVarOf(nick, phase, "die")
    t.wait_until(function()
        local body = level.object_by_id(avatar)
        return edges[key][6] == 2 and body and not body:alive()
    end, 30, "reliable death exit and dead peer avatar")
    t.check(players:GetPeerNetidAt(1) == key and not players:IsPeerWoundedAt(1), "connected corpse is not a rescue target")
    t.check(not players:RequestScriptedRescue(key, name), "corpse rescue refused")
    t.wait_until(function() return players:GetPeerVarOf(nick, phase .. "_ready") == "death" end, 15, "local death exit without a revive")
    players:SetPeerVarOf(nick, phase, "done")
    t.wait_until(function() return players:GetPeerCount() == 0 end, 45, "dead peer to quit")
end

spec.peer = function(t)
    local players, edges, revives = prepare(t)
    local me = XrrNet():GetMySNETID()
    players:SetPeerVar(phase .. "_ready", "yes")
    for round = 1, 2 do
        local host
        t.wait_until(function()
            host = players:GetPeerVar(phase):match("^(%d+)/" .. round .. "$")
            return host ~= nil
        end, 60, "host ready")
        down(t, players)
        t.check(not players:RequestScriptedRescue("local", name), "peer cannot authorize a rescue")
        check_round(t, edges, revives, me, host, round)
        players:SetPeerVar(phase .. "_ready", tostring(round))
    end
    t.wait_until(function() return players:GetPeerVar(phase) == "down" end, 30, "death phase")
    down(t, players)
    t.wait_until(function() return players:GetPeerVar(phase) == "die" end, 30, "host saw wounded peer")
    -- Dead actors get no actor_on_update. Keep the peer connected until the host inspects the body.
    spec.keep_open = true
    local deadline = time_global() + 40000
    local reported = false
    t.main(function()
        level.add_call(function()
            if not reported and edges[me][6] == 2 and #revives == 2 then
                players:SetPeerVar(phase .. "_ready", "death")
                reported = true
            end
            return players:GetPeerVar(phase) == "done" or time_global() > deadline
        end, function() exec_console_cmd("quit") end)
    end)
    db.actor:kill(db.actor)
end

return spec

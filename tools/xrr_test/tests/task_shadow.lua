-- Host + peer: a real bounty task. Its target is a random stalker, usually off the
-- peer's level. The peer anchors the task on a task shadow, on the target squad's
-- anchor (which supersedes a shadow at once), or on the target's own mirror.
local TID  = "bar_dolg_general_petrenko_stalker_task_3"
local TASK = "xrr_test_task"     -- host -> peer: target id
local SEEN = "xrr_test_seen"     -- peer -> host: shadow / mirror / fail

local function peer_nick()
    local players = XrrPlayers()
    for i = 1, players:GetPeerCount() do
        if not players:IsPeerHostAt(i) then return players:GetPeerNicknameAt(i) end
    end
end

return {
    save    = "test_place",
    timeout = 360,

    host = function(t)
        local players = XrrPlayers()
        local nick
        t.wait_until(function() nick = peer_nick(); return nick and nick ~= "" end, 90, "the peer's nickname")

        local _ = tasks_bounty
        xr_effects.setup_bounty_task(db.actor, nil, { TID, "false", "false", "freedom", "bandit" })
        local tm = task_manager.get_task_manager()
        tm:give_task(TID, get_story_object_id("bar_dolg_general_petrenko_stalker"))
        t.wait_until(function() return tm.task_info[TID] and tm.task_info[TID].current_target end, 30, "the task's target")
        local target = tm.task_info[TID].current_target
        t.check(target ~= nil, "bounty task given", tostring(target))

        players:SetPeerVarOf(nick, TASK, tostring(target))
        t.wait_until(function() return players:GetPeerVarOf(nick, SEEN) ~= "" end, 90, "the peer's view of the target")
        local seen = players:GetPeerVarOf(nick, SEEN)
        t.check(seen ~= "fail", "peer anchored the task target", seen)

        tm:set_task_cancelled(TID)
        players:SetPeerVarOf(nick, TASK, "")
        players:SetPeerVarOf(nick, SEEN, "")
    end,

    peer = function(t)
        local players = XrrPlayers()
        t.wait_until(function() return players:GetPeerVar(TASK) ~= "" end, 90, "the host's task")
        local target = tonumber(players:GetPeerVar(TASK))

        local tm = task_manager.get_task_manager()
        local anchor
        t.wait_until(function()
            local ti = tm.task_info[TID]
            anchor = ti and ti.current_target
            return anchor ~= nil and alife_object(anchor) ~= nil
        end, 60, "the peer's task anchored on a record here")

        local sid = _G.xrr_shadow_dedup and _G.xrr_shadow_dedup[target]
        local kind = (sid == anchor and "shadow")
                  or (anchor == target and "mirror")
                  or (XrrAlife():SquadAnchor(target) == anchor and "squad anchor")
                  or "other"
        t.log(string.format("target %d anchored on %d: %s", target, anchor, kind))
        local ok = t.check(kind ~= "other", "the anchor is a known kind", kind)
        if kind == "shadow" then
            local se = alife_object(sid)
            ok = t.check(se and not se.online, "shadow stays offline") and ok
            ok = t.check(not xrr_is_host_owned(sid), "shadow is not the host's") and ok
        elseif kind == "squad anchor" then
            ok = t.check(sid == nil, "the superseded shadow is gone") and ok
        end
        players:SetPeerVar(SEEN, ok and kind or "fail")
        t.wait(3)
    end,
}

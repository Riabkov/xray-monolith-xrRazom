-- Host + peer: a squad as a task giver, read through a member's group_id on the peer.
-- Run with -Peer. The host spawns a stalker squad and gives a sim fetch task whose giver
-- is the squad itself. The peer asks the two patched dialog checks about a member, who
-- is never the giver, so only the squad-mate branch can answer:
--   before   drx_sl_dont_has_npc_task is true: the squad has no open task
--   task     it turns false once the squad's task is open on the peer
--   handin   actor_sim_has_finished_ordered_task is false, then true while the task
--            sits at its completion stage
local PHASE  = "xrr_sq_phase"
local RESULT = "xrr_sq_result"
local TID = "simulation_task_1"
local SQUAD_SECTION = "stalker_sim_squad_novice_3_4"

local function obj(id) return id and level.object_by_id(id) end

local function peer_nick_and_avatar()
    local players = XrrPlayers()
    for i = 1, players:GetPeerCount() do
        if not players:IsPeerHostAt(i) then return players:GetPeerNicknameAt(i), players:GetPeerLocalIdAt(i) end
    end
end

local function host_avatar()
    local players = XrrPlayers()
    for i = 1, players:GetPeerCount() do
        if players:IsPeerHostAt(i) then return players:GetPeerLocalIdAt(i) end
    end
end

local function member_ids(squad)
    local ids = {}
    for member in squad:squad_members() do ids[#ids + 1] = member.id end
    table.sort(ids)
    return ids
end

local function host_phase(t, nick, name, payload)
    local players = XrrPlayers()
    players:SetPeerVarOf(nick, RESULT, "")
    players:SetPeerVarOf(nick, PHASE, name .. "|" .. (payload or ""))
    t.wait_until(function()
        return players:GetPeerVarOf(nick, RESULT):find("^" .. name .. "|") ~= nil
    end, 90, "the peer's verdict on " .. name)
    local verdict = players:GetPeerVarOf(nick, RESULT)
    t.check(verdict == name .. "|ok", "peer: " .. name, verdict)
end

local function peer_wait_phase(t, name)
    local payload
    t.wait_until(function()
        local phase_name, rest = XrrPlayers():GetPeerVar(PHASE):match("^([^|]+)|(.*)$")
        if phase_name == name then payload = rest return true end
        return false
    end, 180, "the host's " .. name .. " phase")
    local sid, rest = payload:match("^(%d+):(.*)$")
    local members = {}
    for id_text in rest:gmatch("%d+") do members[#members + 1] = tonumber(id_text) end
    return tonumber(sid), members
end

local function peer_report(name, ok)
    XrrPlayers():SetPeerVar(RESULT, name .. "|" .. (ok and "ok" or "fail"))
end

return {
    save    = "test_place",
    timeout = 420,

    host = function(t)
        local nick, avatar
        t.wait_until(function()
            nick, avatar = peer_nick_and_avatar()
            local object = obj(avatar)
            return object and t.flat_distance(object:position(), db.actor:position()) < 15
        end, 120, "the peer's avatar next to the host")

        local actor = db.actor
        local lvid = level.vertex_in_direction(actor:level_vertex_id(), actor:direction(), 8)
        local sq = alife_create(SQUAD_SECTION, level.vertex_position(lvid), lvid, actor:game_vertex_id())
        if not sq then t.fail("squad create failed") end
        sq:create_npc(nil, level.vertex_position(lvid), lvid, actor:game_vertex_id())
        local sid, members = sq.id, member_ids(sq)
        t.wait_until(function()
            for _, member in ipairs(members) do if not obj(member) then return false end end
            return sq.online
        end, 60, "the squad online on the host")
        for _, member in ipairs(members) do
            obj(member):force_set_goodwill(5000, db.actor)
            obj(member):force_set_goodwill(5000, obj(avatar))
        end
        local payload = sid .. ":" .. table.concat(members, ",")
        host_phase(t, nick, "before", payload)

        -- What the task's job setup stores: without it the status functor fails the task.
        -- setup_fetch_task itself reads the dialog speaker. An item nobody holds 99 of
        -- keeps the host from completing it.
        save_var(db.actor, "simulation_task_1_fetch", "af_fire")
        save_var(db.actor, "simulation_task_1_fetch_count", 99)
        local tm = task_manager.get_task_manager()
        tm:give_task(TID, sid)
        t.wait_until(function() return tm.task_info[TID] ~= nil end, 10, "the task given on the host")
        t.check(tm.task_info[TID].task_giver_id == sid, "host task giver is the squad",
            tostring(tm.task_info[TID].task_giver_id))
        host_phase(t, nick, "task", payload)

        tm:set_task_cancelled(TID)
        save_var(db.actor, "simulation_task_1_fetch", nil)
        save_var(db.actor, "simulation_task_1_fetch_count", nil)
        sq:remove_squad()
        XrrPlayers():SetPeerVarOf(nick, PHASE, "")
        XrrPlayers():SetPeerVarOf(nick, RESULT, "")
        t.wait(6)
    end,

    peer = function(t)
        local host_avatar_id = host_avatar()
        t.check(host_avatar_id ~= nil, "host avatar found", tostring(host_avatar_id))
        t.cmd("xrr_goto " .. host_avatar_id)

        do
            local sid, members = peer_wait_phase(t, "before")
            t.wait_until(function()
                local squad = alife_object(sid)
                return squad and squad:npc_count() == #members and obj(members[#members]) ~= nil
            end, 60, "the squad and its members here")
            local member = obj(members[#members])
            local ok = t.check(alife_object(member:id()).group_id == sid, "member names its squad")
            ok = t.check(dialogs.drx_sl_dont_has_npc_task(db.actor, member) == true,
                "before: the squad has no open task") and ok
            peer_report("before", ok)
        end

        do
            local sid, members = peer_wait_phase(t, "task")
            local tm = task_manager.get_task_manager()
            t.wait_until(function()
                local tsk = tm.task_info[TID]
                return tsk and tsk.task_giver_id == sid and db.actor:get_task(TID, true) ~= nil
            end, 60, "the squad's task here")
            local member = obj(members[#members])
            local ok = t.check(member:id() ~= sid, "the member is not the giver itself")
            ok = t.check(dialogs.drx_sl_dont_has_npc_task(db.actor, member) == false,
                "task: the squad's open task counts for its member") and ok

            ok = t.check(not dialogs.actor_sim_has_finished_ordered_task(db.actor, member),
                "handin: not finished before its completion stage") and ok
            -- One tick, set and restored: no task check runs in between.
            local tsk = tm.task_info[TID]
            local stage_was = tsk.stage
            tsk.stage = task_manager.task_ini:r_float_ex(TID, "stage_complete") or 254
            local finished = dialogs.actor_sim_has_finished_ordered_task(db.actor, member)
            tsk.stage = stage_was
            ok = t.check(finished, "handin: a squad-mate can hand in the squad's task") and ok
            peer_report("task", ok)
        end
        t.wait(6)
    end,
}

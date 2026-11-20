-- Host + peer: the creature/mirror revalidation fixes a script can observe. Run with -Peer.
--   companion  the peer's companion-mode cycle advances with an empty roster
--   fight      an NPC fighting only the peer's avatar passes is_enemy_fighting_actor on the
--              host, and stays out of fighting_with_actor_npcs (the host-combat table)
local PHASE  = "xrr_cm_phase"    -- host -> peer: "<name>"
local RESULT = "xrr_cm_result"   -- peer -> host: "<name>|ok" or "<name>|fail"
local SQUAD_SECTION = "monolith_sim_squad_novice"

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

local function host_phase(t, nick, name, timeout)
    local players = XrrPlayers()
    players:SetPeerVarOf(nick, RESULT, "")
    players:SetPeerVarOf(nick, PHASE, name)
    t.wait_until(function()
        return players:GetPeerVarOf(nick, RESULT):find("^" .. name .. "|") ~= nil
    end, timeout or 90, "the peer's verdict on " .. name)
    local verdict = players:GetPeerVarOf(nick, RESULT)
    t.check(verdict == name .. "|ok", "peer: " .. name, verdict)
end

local function peer_wait_phase(t, name, timeout)
    t.wait_until(function()
        -- Owner-applied health: the fight phase's NPCs shoot this player.
        db.actor:set_health_ex(1)
        return XrrPlayers():GetPeerVar(PHASE) == name
    end, timeout or 180, "the host's " .. name .. " phase")
end

local function peer_report(name, ok)
    XrrPlayers():SetPeerVar(RESULT, name .. "|" .. (ok and "ok" or "fail"))
end

return {
    save    = "test_place",
    timeout = 600,

    host = function(t)
        local players = XrrPlayers()
        local nick, avatar
        t.wait_until(function()
            nick, avatar = peer_nick_and_avatar()
            local object = obj(avatar)
            return object and t.flat_distance(object:position(), db.actor:position()) < 15
        end, 120, "the peer's avatar next to the host")

        host_phase(t, nick, "companion")

        -- fight: friendly to the host, hostile to the avatar.
        local actor = db.actor
        local lvid = level.vertex_in_direction(actor:level_vertex_id(), actor:direction(), 20)
        local sq = alife_create(SQUAD_SECTION, level.vertex_position(lvid), lvid, actor:game_vertex_id())
        if not sq then t.fail("squad create failed") end
        sq:create_npc(nil, level.vertex_position(lvid), lvid, actor:game_vertex_id())
        local members = {}
        for member in sq:squad_members() do members[#members + 1] = member.id end
        t.wait_until(function()
            for _, member_id in ipairs(members) do if not obj(member_id) then return false end end
            return sq.online
        end, 60, "the squad online on the host")
        for _, member_id in ipairs(members) do
            obj(member_id):force_set_goodwill(5000, db.actor)
            obj(member_id):force_set_goodwill(-5000, obj(avatar))
        end

        -- Whether the AI engages on its own is not this test's business: drive the
        -- callback the engine raises for a perceived enemy.
        local fighter = obj(members[1])
        t.check(not xr_conditions.is_enemy_fighting_actor(fighter, actor),
            "fight: not fighting a player before the callback")
        local engaged = xr_combat_ignore.action_process_enemy.enemy_callback({}, fighter, obj(avatar))
        t.check(engaged == true, "fight: enemy_callback accepts the avatar", tostring(engaged))
        t.check(xr_conditions.is_enemy_fighting_actor(fighter, actor) == true,
            "fight: the avatar's attacker passes is_enemy_fighting_actor")
        t.check(not xr_combat_ignore.fighting_with_actor_npcs[fighter:id()],
            "fight: the avatar's attacker stays out of fighting_with_actor_npcs", tostring(fighter:id()))

        -- The id is read before the release frees the record, and the wait tests the
        -- section too: a fresh mint takes the lowest free id, which this one just was.
        local squad_id = sq.id
        sq:remove_squad()
        t.wait_until(function()
            local se = alife_object(squad_id)
            return se == nil or se:section_name() ~= SQUAD_SECTION
        end, 30, "the squad released on the host")
        local holder = alife_object(squad_id)
        if holder then
            t.log(string.format("the squad's id %d was taken again by %s", squad_id, holder:section_name()))
        end
        host_phase(t, nick, "end")
        players:SetPeerVarOf(nick, PHASE, "")
        players:SetPeerVarOf(nick, RESULT, "")
        t.wait(6)
    end,

    peer = function(t)
        local host_avatar_id = host_avatar()
        t.check(host_avatar_id ~= nil, "host avatar found", tostring(host_avatar_id))
        t.cmd("xrr_goto " .. host_avatar_id)

        peer_wait_phase(t, "companion")
        do
            local ok = true
            if #axr_companions.list_actor_squad_by_id() > 0 then
                t.log("companion: the roster is not empty, skipped")
            else
                local m0 = axr_companions.get_companion_combat_mode()
                axr_companions.cycle_companions_combat_mode(nil, true)
                local m1 = axr_companions.get_companion_combat_mode()
                axr_companions.cycle_companions_combat_mode(nil, true)
                local m2 = axr_companions.get_companion_combat_mode()
                ok = t.check(m1 ~= m0, "companion: an empty-roster cycle advances the mode",
                    tostring(m0) .. " -> " .. tostring(m1))
                ok = t.check(m2 == m0, "companion: a second cycle returns to the start",
                    tostring(m2)) and ok
            end
            peer_report("companion", ok)
        end

        peer_wait_phase(t, "end", 240)
        peer_report("end", true)
    end,
}

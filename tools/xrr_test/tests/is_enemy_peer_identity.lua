-- Host + peer: xr_combat_ignore.is_enemy runs vanilla's player rules for an avatar under
-- the peer's identity. Checks the name rule, the bribe decline, a single on_enemy_eval
-- dispatch, the restored SendScriptCallback, and logs every online stalker whose verdict
-- on the avatar differs from its verdict on the host (expected only where the two players
-- stand at different distances).
local function peer_avatar()
    local players = XrrPlayers()
    for i = 1, players:GetPeerCount() do
        if not players:IsPeerHostAt(i) then
            local obj = level.object_by_id(players:GetPeerLocalIdAt(i))
            if obj then return obj end
        end
    end
end

-- A fixture with few stalkers near the players (GAMMA's test_place) gets two squads in
-- front of the host, friendly until a check makes them hostile.
local SQUAD_SECTION = "monolith_sim_squad_novice"
local function spawn_nearby(t, av)
    local near = 0
    for i = 1, 65534 do
        local object = level.object_by_id(i)
        if object and IsStalker(object) and object:alive() and i ~= av:id()
            and object:position():distance_to(av:position()) < 60 then near = near + 1 end
    end
    if near >= 4 then return {} end
    local actor, squads = db.actor, {}
    for squad_number = 1, 2 do
        local lvid = level.vertex_in_direction(actor:level_vertex_id(), actor:direction(), 15 + 10 * squad_number)
        local sq = alife_create(SQUAD_SECTION, level.vertex_position(lvid), lvid, actor:game_vertex_id())
        if sq then
            sq:create_npc(nil, level.vertex_position(lvid), lvid, actor:game_vertex_id())
            squads[#squads + 1] = sq
        end
    end
    t.wait_until(function()
        for _, sq in ipairs(squads) do
            if not sq.online then return false end
            for member in sq:squad_members() do if not level.object_by_id(member.id) then return false end end
        end
        return true
    end, 60, "the nearby squads online")
    for _, sq in ipairs(squads) do
        for member in sq:squad_members() do
            local object = level.object_by_id(member.id)
            object:force_set_goodwill(5000, db.actor)
            object:force_set_goodwill(5000, av)
        end
    end
    t.log(string.format("%d stalkers within 60 m: spawned %d squads", near, #squads))
    return squads
end

-- Logged, not judged: release timing is not this test's business.
local function remove_squads(t, squads)
    for _, sq in ipairs(squads) do sq:remove_squad() end
    local stop = time_global() + 30000
    local left
    repeat
        left = 0
        for _, sq in ipairs(squads) do if alife_object(sq.id) then left = left + 1 end end
        if left > 0 then t.wait(0.5) end
    until left == 0 or time_global() > stop
    if left > 0 then t.log(left .. " spawned squad(s) still registered after 30 s") end
end

local function first_stalker()
    for i = 1, 65534 do
        local object = level.object_by_id(i)
        if object and IsStalker(object) and object:alive() and not XrrPlayers():IsPlayerDummy(i) then return object end
    end
end

return {
    save    = "29",
    timeout = 300,

    host = function(t)
        local av
        t.wait_until(function() av = peer_avatar() return av ~= nil end, 90, "the peer's avatar")
        local squads = spawn_nearby(t, av)
        local npc = first_stalker()
        if not npc then t.fail("no online stalker") end

        local cen = xr_conditions.check_enemy_name
        t.check(not cen(av, npc, { "actor" }), "avatar is not named actor outside its identity")
        t.check(XrrPlayerIdentityCall(av, cen, av, npc, { "actor" }),
                "avatar answers to the player's name under its identity")
        t.check(not XrrPlayerIdentityCall(av, cen, av, npc, { "sim_default" }),
                "the identity name does not match other patterns")

        t.check(XrrPlayerIdentityCall(av, xr_bribe.at_peace, "bandit", "stalker", 1e9) == false,
                "vanilla ceasefire declined under a peer's identity")

        local send_before = _G.SendScriptCallback
        local evals = 0
        local function count(obj, enemy) if enemy:id() == av:id() then evals = evals + 1 end end
        RegisterScriptCallback("on_enemy_eval", count)
        xr_combat_ignore.is_enemy(npc, av)
        UnregisterScriptCallback("on_enemy_eval", count)
        t.check(evals == 1, "on_enemy_eval dispatched once for an avatar", tostring(evals))
        t.check(_G.SendScriptCallback == send_before, "SendScriptCallback restored")
        t.check(AC_ID == 0 and db.actor:id() == 0, "identity restored")

        -- Hostile to both players for the length of one synchronous sweep, then restored,
        -- so every stalker's verdict comes from the rules rather than from relations.
        local total, differ, host_true, peer_true, with_cond = 0, 0, 0, 0, 0
        for i = 1, 65534 do
            local object = level.object_by_id(i)
            if object and IsStalker(object) and object:alive() and i ~= av:id() then
                total = total + 1
                local gw_host, gw_peer = object:goodwill(db.actor), object:goodwill(av)
                object:force_set_goodwill(-5000, db.actor)
                object:force_set_goodwill(-5000, av)
                local on_host = xr_combat_ignore.is_enemy(object, db.actor) and true or false
                local on_peer = xr_combat_ignore.is_enemy(object, av) and true or false
                object:force_set_goodwill(gw_host, db.actor)
                object:force_set_goodwill(gw_peer, av)
                local st = db.storage[i] and db.storage[i].overrides
                if st and st.combat_ignore then with_cond = with_cond + 1 end
                host_true = host_true + (on_host and 1 or 0)
                peer_true = peer_true + (on_peer and 1 or 0)
                if on_host ~= on_peer then
                    differ = differ + 1
                    local now = time_global()
                    t.log(string.format("differs: %s host=%s (%.0f m, sees %s, mem %ds) peer=%s (%.0f m, sees %s, mem %ds)"
                        .. " combat_ignore=%s",
                        object:name(), tostring(on_host), object:position():distance_to(db.actor:position()),
                        tostring(object:see(db.actor)), (now - object:memory_time(db.actor)) / 1000,
                        tostring(on_peer), object:position():distance_to(av:position()),
                        tostring(object:see(av)), (now - object:memory_time(av)) / 1000,
                        tostring(st and st.combat_ignore and true or false)))
                end
            end
        end
        t.log(string.format("is_enemy when hostile: %d stalkers (%d with combat_ignore_cond), "
            .. "enemy of host %d, of peer %d, %d differ", total, with_cond, host_true, peer_true, differ))
        t.check(differ * 4 <= total, "verdicts mostly agree between host and peer",
                differ .. " of " .. total)
        t.check(_G.SendScriptCallback == send_before and AC_ID == 0, "globals intact after the sweep")
        remove_squads(t, squads)
    end,

    peer = function(t)
        t.wait(60)
    end,
}

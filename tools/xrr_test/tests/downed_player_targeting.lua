-- Host + peer: a downed player is left for any other enemy, by mutants and stalkers alike,
-- and is attacked again once it is the only enemy left
-- (docs/engine/npcs-against-players.md, holding and switching targets).
-- The peer downs itself and holds its health under the entry threshold; the host spawns a
-- dog and a stalker beside the peer, hits each, and watches who they target. Needs a spot
-- with no other NPCs near: test_place, vanilla or -Gamma (in the Bar the guards join in).
local PHASE = "xrr_t_phase"   -- host -> peer: "down" | "end"
local STATE = "xrr_t_state"   -- peer -> host: "downed"
local HELD_HP = 0.08          -- under XRR_WND_ENTER_T, above death

-- alife_release does nothing for a creature with no squad, as in vanilla, and both the
-- dogs and the stalker here are spawned without one.
local function release(id)
    if alife_object(id) then xrr_release_entity(id) end
end

-- God mode skips the condition tick, so a player still downed when it comes back on
-- would stay downed through every later test.
local function stand_up_and_restore_god(god)
    if db.actor:alive() then db.actor:set_health_ex(1) end
    if XrrPlayers():IsLocalWounded() then exec_console_cmd("xrr_wounded_debug exit") end
    exec_console_cmd("g_god " .. (god and "on" or "off"))
end

local function peer_entry()
    local players = XrrPlayers()
    for i = 1, players:GetPeerCount() do
        if not players:IsPeerHostAt(i) then
            local obj = level.object_by_id(players:GetPeerLocalIdAt(i))
            if obj then return players:GetPeerNicknameAt(i), obj, i end
        end
    end
end

local function spawn_beside(section, target)
    local lvid = level.vertex_in_direction(target:level_vertex_id(), target:direction(), 3)
    return alife_create(section, level.vertex_position(lvid), lvid, target:game_vertex_id())
end

local function wait_online(t, se, what, spawned)
    spawned[#spawned + 1] = se.id
    t.wait_until(function() return level.object_by_id(se.id) ~= nil end, 60, what .. " online")
    return level.object_by_id(se.id)
end

local function hit_from_host(obj)
    local hit_data = hit()
    hit_data.draftsman = db.actor
    hit_data.type = hit.fire_wound
    hit_data.power = 0.01
    hit_data.impulse = 1
    hit_data.direction = vector():sub(obj:position(), db.actor:position()):normalize()
    obj:hit(hit_data)
end

local function target_of(obj, stalker)
    local enemy = stalker and obj:best_enemy() or obj:get_enemy()
    return enemy and enemy:id()
end

return {
    save    = "test_place",
    timeout = 360,

    host = function(t)
        -- God mode skips the condition tick, so a downed player could never get up.
        local god, rescue = get_console_cmd(1, "g_god"), get_console_cmd(1, "xrr_rescue")
        t.cmd("g_god off")
        t.cmd("xrr_rescue 1")
        local players = XrrPlayers()
        local nick, av, idx
        local spawned = {}
        t.defer(function()
            for _, id in ipairs(spawned) do release(id) end
            if nick then
                players:SetPeerVarOf(nick, PHASE, "")
                players:SetPeerVarOf(nick, STATE, "")
            end
            stand_up_and_restore_god(god)
            t.cmd("xrr_rescue " .. (rescue and "on" or "off"))
        end)
        t.wait_until(function()
            nick, av, idx = peer_entry()
            return av and av:position():distance_to(db.actor:position()) < 5
        end, 120, "the peer's avatar beside the host")

        players:SetPeerVarOf(nick, PHASE, "down")
        t.wait_until(function() return players:IsPeerWoundedAt(idx) end, 30, "the peer downed")
        t.wait(1)

        local function refill() if db.actor:alive() then db.actor:set_health_ex(1) end end
        -- want = an id to reach; avoid = an id the target must settle off (any other is fine).
        local function watch(obj, stalker, want, avoid, sec, what)
            local stop, got = time_global() + sec * 1000, nil
            while time_global() < stop do
                refill()
                got = target_of(obj, stalker)
                if (want and got == want) or (avoid and got and got ~= avoid) then break end
                t.wait(0.1)
            end
            local ok = (want and got == want) or (avoid and got ~= nil and got ~= avoid)
            t.check(ok, what, string.format("target %s (host 0, peer %d)", tostring(got), av:id()))
        end

        -- Mutant 3 m from the downed avatar; the host is further but hits it.
        local dog_se = spawn_beside("dog_weak", av)
        local dog = wait_online(t, dog_se, "the dog", spawned)
        hit_from_host(dog)
        watch(dog, false, nil, av:id(), 10, "dog: takes another enemy over the nearer downed peer")

        -- Stalker hostile to both players, same check through best_enemy().
        local st_se = spawn_beside("sim_default_bandit_0", av)
        local st = wait_online(t, st_se, "the stalker", spawned)
        st:force_set_goodwill(-5000, db.actor)
        st:force_set_goodwill(-5000, av)
        hit_from_host(st)
        watch(st, true, nil, av:id(), 15, "stalker: takes another enemy over the downed peer")
        release(st_se.id)

        -- Alone: the peer stands, walks off from the host, shoots a fresh dog (relayed, so the
        -- dog knows it the way a fight would) and goes down again. The dog must stay on it.
        release(dog_se.id)
        local function phase(name)
            players:SetPeerVarOf(nick, PHASE, name)
            t.wait_until(function() return players:GetPeerVarOf(nick, STATE) == name end, 60, "peer " .. name)
        end
        phase("up")
        phase("far")
        t.log(string.format("host now %.0f m from the peer", db.actor:position():distance_to(av:position())))
        local lone_se = spawn_beside("dog_weak", av)
        local lone = wait_online(t, lone_se, "the second dog", spawned)
        t.wait(2)
        phase("hit:" .. lone_se.id)
        players:SetPeerVarOf(nick, PHASE, "down")
        t.wait_until(function() return players:IsPeerWoundedAt(idx) end, 30, "the peer downed again")
        watch(lone, false, av:id(), nil, 20, "dog: a lone downed peer is still its target")
        release(lone_se.id)
        players:SetPeerVarOf(nick, PHASE, "end")
        t.wait_until(function() return not players:IsPeerWoundedAt(idx) end, 30, "the peer back up")
        t.wait(3)
    end,

    peer = function(t)
        local god = get_console_cmd(1, "g_god")
        t.cmd("g_god off")
        t.defer(function() stand_up_and_restore_god(god) end)
        local players = XrrPlayers()
        -- Stand beside the host as a join leaves the players: an earlier test's xrr_goto
        -- may have left this actor on the AI graph, below a host on a raised spot.
        local host
        t.wait_until(function()
            for i = 1, players:GetPeerCount() do
                if players:IsPeerHostAt(i) then host = level.object_by_id(players:GetPeerLocalIdAt(i)) end
            end
            return host ~= nil
        end, 30, "the host's avatar")
        local at = host:position()
        db.actor:set_actor_position(vector():set(at.x + 1, at.y, at.z))
        t.wait_until(function() return players:GetPeerVar(PHASE) == "down" end, 180, "the host's down phase")
        while true do
            local ph = players:GetPeerVar(PHASE)
            if ph == "end" then break end
            if ph == "down" then
                if db.actor:alive() then db.actor:set_health_ex(HELD_HP) end
            elseif ph == "up" and players:GetPeerVar(STATE) ~= "up" then
                db.actor:set_health_ex(1)
                t.wait_until(function() return not players:IsLocalWounded() end, 20, "up again")
                players:SetPeerVar(STATE, "up")
            elseif ph == "far" and players:GetPeerVar(STATE) ~= "far" then
                for _ = 1, 4 do
                    local vertex = level.vertex_in_direction(db.actor:level_vertex_id(), db.actor:direction(), 100)
                    db.actor:set_actor_position(level.vertex_position(vertex))
                    t.wait(0.5)
                end
                players:SetPeerVar(STATE, "far")
            elseif ph:find("^hit:") and players:GetPeerVar(STATE) ~= ph then
                local dog = level.object_by_id(tonumber(ph:sub(5)))
                if dog then
                    local hit_data = hit()
                    hit_data.draftsman = db.actor
                    hit_data.type = hit.fire_wound
                    hit_data.power = 0.01
                    hit_data.impulse = 1
                    hit_data.direction = vector():sub(dog:position(), db.actor:position()):normalize()
                    dog:hit(hit_data)
                end
                t.check(dog ~= nil, "the dog's mirror is here to shoot")
                players:SetPeerVar(STATE, ph)
            end
            t.wait(0.1)
        end
        db.actor:set_health_ex(1)
        t.wait(5)
    end,
}

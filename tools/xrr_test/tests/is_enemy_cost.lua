-- Measurement, host + peer: what xr_combat_ignore.is_enemy costs for each target kind.
-- 1. Micro-benchmark over every online stalker, made hostile to both players for the
--    synchronous loop: host as enemy (vanilla body), avatar (identity path), and the old
--    avatar path (on_enemy_eval + relation test) re-created here. Time and Lua garbage.
-- 2. Live: the stalkers nearest the avatar turn hostile to both players for LIVE_SEC; a
--    counting wrapper outside every patch records calls and time per target kind.
-- Logs numbers only. Both players refill their own health meanwhile.
local ROUNDS   = 50
local LIVE_SEC = 25
local FIGHTERS = 4
local DONE     = "xrr_t_cost_done"

local function peer_entry()
    local players = XrrPlayers()
    for i = 1, players:GetPeerCount() do
        if not players:IsPeerHostAt(i) then
            local obj = level.object_by_id(players:GetPeerLocalIdAt(i))
            if obj then return players:GetPeerNicknameAt(i), obj end
        end
    end
end

-- A fixture with few stalkers near the players (GAMMA's test_place) gets two squads in
-- front of the host, friendly until the live phase makes the nearest hostile.
local SQUAD_SECTION = "monolith_sim_squad_novice"
local function spawn_nearby(t, av)
    local near = 0
    for i = 1, 65534 do
        local object = level.object_by_id(i)
        if object and IsStalker(object) and object:alive() and i ~= av:id()
            and object:position():distance_to(av:position()) < 60 then near = near + 1 end
    end
    if near >= FIGHTERS then return {} end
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

local function stalkers(av)
    local out = {}
    for i = 1, 65534 do
        local object = level.object_by_id(i)
        if object and IsStalker(object) and object:alive() and i ~= av:id() then out[#out + 1] = object end
    end
    return out
end

local function old_avatar_path(object, av)
    local flags = { override = false, result = false }
    XrrAvatarAwareCall(SendScriptCallback, "on_enemy_eval", object, av, flags)
    if flags.override then return flags.result end
    return object:alive() and av:alive() and object:relation(av) >= 2
end

local function set_hostile(list, av, saved)
    for _, object in ipairs(list) do
        saved[object:id()] = { object:goodwill(db.actor), object:goodwill(av) }
        object:force_set_goodwill(-5000, db.actor)
        object:force_set_goodwill(-5000, av)
    end
end

local function restore(list, av, saved)
    for _, object in ipairs(list) do
        local goodwill = saved[object:id()]
        if goodwill and object:alive() then
            object:force_set_goodwill(goodwill[1], db.actor)
            object:force_set_goodwill(goodwill[2], av)
        end
    end
end

local function bench(list, fn, target)
    local timer = profile_timer()
    collectgarbage("collect")
    collectgarbage("stop")
    local kb0 = collectgarbage("count")
    timer:start()
    for _ = 1, ROUNDS do
        for _, object in ipairs(list) do fn(object, target) end
    end
    timer:stop()
    local kb = collectgarbage("count") - kb0
    collectgarbage("restart")
    local calls = ROUNDS * #list
    return timer:time() / calls, kb * 1024 / calls
end

local function refill()
    if db.actor:alive() then db.actor:set_health_ex(1) end
end

return {
    save    = "29",
    timeout = 300,

    host = function(t)
        local nick, av
        t.wait_until(function() nick, av = peer_entry() return av ~= nil end, 90, "the peer's avatar")
        local squads = spawn_nearby(t, av)
        local all = stalkers(av)
        local is_enemy = xr_combat_ignore.is_enemy

        local saved = {}
        set_hostile(all, av, saved)
        local us_h, b_h = bench(all, is_enemy, db.actor)
        local us_p, b_p = bench(all, is_enemy, av)
        local us_o, b_o = bench(all, old_avatar_path, av)
        restore(all, av, saved)
        t.log(string.format("bench (%d stalkers x %d): host %.2f us %.0f B/call | avatar now %.2f us %.0f B/call"
            .. " | avatar old %.2f us %.0f B/call", #all, ROUNDS, us_h, b_h, us_p, b_p, us_o, b_o))

        table.sort(all, function(first, second)
            return first:position():distance_to_sqr(av:position()) < second:position():distance_to_sqr(av:position())
        end)
        local fighters = {}
        for i = 1, math.min(FIGHTERS, #all) do fighters[i] = all[i] end

        local stats = { host = { 0, profile_timer() }, avatar = { 0, profile_timer() }, other = { 0, profile_timer() } }
        local inner = xr_combat_ignore.is_enemy
        xr_combat_ignore.is_enemy = function(obj, enemy, no_memory)
            local id = enemy and enemy:id()
            local stat = id == 0 and stats.host or (id == av:id() and stats.avatar or stats.other)
            stat[1] = stat[1] + 1
            stat[2]:start()
            local result = inner(obj, enemy, no_memory)
            stat[2]:stop()
            return result
        end

        local fsaved = {}
        set_hostile(fighters, av, fsaved)
        local frames, stop = 0, time_global() + LIVE_SEC * 1000
        while time_global() < stop do
            refill()
            frames = frames + 1
            t.wait(0.02)
        end
        xr_combat_ignore.is_enemy = inner
        for _, object in ipairs(fighters) do
            local be = object:alive() and object:best_enemy()
            t.log(string.format("fighter %s: alive=%s sees host=%s peer=%s best_enemy=%s rel host=%d peer=%d",
                object:name(), tostring(object:alive()), tostring(object:alive() and object:see(db.actor)),
                tostring(object:alive() and object:see(av)), be and be:name() or "none",
                object:relation(db.actor), object:relation(av)))
        end
        restore(fighters, av, fsaved)

        for _, key in ipairs({ "host", "avatar", "other" }) do
            local count, tm = stats[key][1], stats[key][2]:time()
            t.log(string.format("live %ds, %d fighters, %d frames: %-6s %5d calls (%.1f/s)  %.0f us total"
                .. "  %.2f us/call  %.3f ms/s", LIVE_SEC, #fighters, frames, key, count, count / LIVE_SEC, tm,
                count > 0 and tm / count or 0, tm / 1000 / LIVE_SEC))
        end
        for _, sq in ipairs(squads) do sq:remove_squad() end
        t.wait_until(function()
            for _, sq in ipairs(squads) do if alife_object(sq.id) then return false end end
            return true
        end, 30, "the spawned squads released")
        XrrPlayers():SetPeerVarOf(nick, DONE, "1")
        t.wait(3)
        XrrPlayers():SetPeerVarOf(nick, DONE, "")
        t.check(true, "measured")
    end,

    peer = function(t)
        local players = XrrPlayers()
        local stop = time_global() + 200000
        while players:GetPeerVar(DONE) ~= "1" and time_global() < stop do
            refill()
            t.wait(0.02)
        end
        t.wait(2)
    end,
}

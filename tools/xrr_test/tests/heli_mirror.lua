-- Host + peer: a helicopter the host spawns is mirrored on the peer. The host flies it
-- past both players and publishes its position; the peer's copy must follow it. Then the
-- host kills it and blows it up; the peer's copy must die or go.
-- The spawn is utils_stpk.spawn_heli's, lifted 25 m and set 30 m ahead of the host.
local HELI_VAR = "xrr_t_heli_id"     -- host -> peer: the heli's id
local POS_VAR = "xrr_t_heli_pos"     -- host -> peer: "<seq>|x,y,z" while it flies
local PHASE_VAR = "xrr_t_heli_phase" -- host -> peer: "fly" | "die" | "explode"
local STAGE_VAR = "xrr_t_heli_stage" -- peer -> host: "seen" | "followed" | "dead" | "gone"
local HELI_DEAD = 1                  -- CHelicopter::eDead
local FLY_SPEED = 8                  -- m/s, so the stream's lag stays a few metres
local FLY_SEC = 12
local FOLLOW_TOLERANCE = 10          -- metres between the host's published and the peer's pose

local function peer_nick_and_avatar()
    local players = XrrPlayers()
    for i = 1, players:GetPeerCount() do
        if not players:IsPeerHostAt(i) then
            return players:GetPeerNicknameAt(i), players:GetPeerLocalIdAt(i)
        end
    end
end

local function host_avatar()
    local players = XrrPlayers()
    for i = 1, players:GetPeerCount() do
        if players:IsPeerHostAt(i) then return players:GetPeerLocalIdAt(i) end
    end
end

local function spawn_heli(pos)
    local actor = db.actor
    local se_obj = alife_create("helicopter", pos, actor:level_vertex_id(), actor:game_vertex_id())
    if not se_obj then return nil end
    local data = utils_stpk.get_heli_data(se_obj)
    if data then
        data.visual_name = [[dynamics\vehicles\mi2\veh_mi2_01]]
        data.motion_name = [[helicopter\aaa.anm]]
        data.startup_animation = "idle"
        data.skeleton_name = "idle"
        data.engine_sound = [[vehicles\helicopter\helicopter]]
        data.custom_data = "[logic]\n cfg = scripts\\heli.ltx"
        utils_stpk.set_heli_data(data, se_obj)
    end
    return se_obj.id
end

local function heli_of(id)
    local obj = id and level.object_by_id(id)
    return obj and obj:get_helicopter(), obj
end

local function parse_pos(value)
    local seq, pos_x, pos_y, pos_z = value:match("^(%d+)|([-%d.]+),([-%d.]+),([-%d.]+)$")
    if not seq then return nil end
    return tonumber(seq), vector():set(tonumber(pos_x), tonumber(pos_y), tonumber(pos_z))
end

local function gone_or_dead(id)
    local heli = heli_of(id)
    return heli == nil or heli:GetState() == HELI_DEAD
end

return {
    save    = "test_place",
    timeout = 360,

    host = function(t)
        local players = XrrPlayers()
        local nick, avatar, id
        t.defer(function()
            if id and alife_object(id) then xrr_release_entity(id) end
            if nick then
                for _, key in ipairs({ HELI_VAR, POS_VAR, PHASE_VAR, STAGE_VAR }) do
                    players:SetPeerVarOf(nick, key, "")
                end
            end
        end)
        local function wait_stage(stage, sec)
            t.wait_until(function() return players:GetPeerVarOf(nick, STAGE_VAR) == stage end,
                         sec, "the peer's '" .. stage .. "' stage")
        end
        t.wait_until(function()
            nick, avatar = peer_nick_and_avatar()
            local avatar_obj = avatar and level.object_by_id(avatar)
            return avatar_obj and t.flat_distance(avatar_obj:position(), db.actor:position()) < 15
        end, 90, "the peer's avatar next to the host")

        local actor_pos, dir = db.actor:position(), db.actor:direction()
        dir.y = 0
        dir:normalize()
        local start = vector():set(actor_pos.x + dir.x * 30, actor_pos.y + 25, actor_pos.z + dir.z * 30)
        id = spawn_heli(start)
        if not id then t.fail("alife_create(\"helicopter\") returned nil") end
        t.log("spawned heli " .. id)
        t.wait_until(function() return heli_of(id) ~= nil end, 60, "the heli online on the host")
        players:SetPeerVarOf(nick, HELI_VAR, tostring(id))
        wait_stage("seen", 90)

        -- Across the players' line of sight, at the spawn altitude.
        local heli, obj = heli_of(id)
        local first = obj:position()
        local dest = vector():set(first.x - dir.z * 120, first.y, first.z + dir.x * 120)
        heli:SetMaxVelocity(FLY_SPEED)
        heli:SetDestPosition(dest)
        players:SetPeerVarOf(nick, PHASE_VAR, "fly")
        local seq, stop = 0, time_global() + FLY_SEC * 1000
        while time_global() < stop do
            obj = level.object_by_id(id)
            if not obj then t.fail("the heli went offline on the host mid-flight") end
            local pos = obj:position()
            seq = seq + 1
            players:SetPeerVarOf(nick, POS_VAR, string.format("%d|%.2f,%.2f,%.2f", seq, pos.x, pos.y, pos.z))
            t.wait(0.25)
        end
        local moved = obj:position():distance_to(first)
        t.check(moved > 20, "host: the heli flew", string.format("%.1f m in %d s", moved, FLY_SEC))
        wait_stage("followed", 60)

        heli = heli_of(id)
        heli:Die()
        t.check(heli:GetState() == HELI_DEAD, "host: the heli is dead", tostring(heli:GetState()))
        players:SetPeerVarOf(nick, PHASE_VAR, "die")
        wait_stage("dead", 60)

        heli = heli_of(id)
        if heli then heli:Explode() end
        players:SetPeerVarOf(nick, PHASE_VAR, "explode")
        wait_stage("gone", 60)
    end,

    peer = function(t)
        local players = XrrPlayers()
        local host = host_avatar()
        if not host then t.fail("host avatar not found") end
        t.cmd("xrr_goto " .. host)

        local id
        t.wait_until(function()
            id = tonumber(players:GetPeerVar(HELI_VAR))
            return id ~= nil
        end, 150, "the host's heli id")
        t.wait_until(function() return heli_of(id) ~= nil end, 60, "the heli's copy online here")
        t.check(true, "peer: an online helicopter with the host's id")
        players:SetPeerVar(STAGE_VAR, "seen")

        t.wait_until(function() return players:GetPeerVar(PHASE_VAR) == "fly" end, 60, "the host's flight")
        local _, obj = heli_of(id)
        local first = obj:position()
        local last_seq, samples, within, worst = 0, 0, 0, 0
        local stop = time_global() + (FLY_SEC - 2) * 1000
        while time_global() < stop do
            local seq, host_pos = parse_pos(players:GetPeerVar(POS_VAR))
            local _, copy = heli_of(id)
            if not copy then t.fail("the heli's copy went offline mid-flight") end
            if seq and seq ~= last_seq then
                last_seq = seq
                local err = copy:position():distance_to(host_pos)
                samples = samples + 1
                if err <= FOLLOW_TOLERANCE then within = within + 1 end
                if err > worst then worst = err end
            end
            obj = copy
            t.wait(0.1)
        end
        local detail = string.format("%d of %d samples within %d m, worst %.1f m", within, samples,
                                     FOLLOW_TOLERANCE, worst)
        t.log(detail)
        t.check(samples >= 20 and within >= samples * 0.9, "peer: the copy follows the host's heli", detail)
        local moved = obj:position():distance_to(first)
        t.check(moved > 15, "peer: the copy moved", string.format("%.1f m", moved))
        players:SetPeerVar(STAGE_VAR, "followed")

        t.wait_until(function() return players:GetPeerVar(PHASE_VAR) == "die" end, 60, "the host's kill")
        t.wait_until(function() return gone_or_dead(id) end, 30, "the copy to die")
        t.check(gone_or_dead(id), "peer: the copy died with the host's heli")
        players:SetPeerVar(STAGE_VAR, "dead")

        t.wait_until(function() return players:GetPeerVar(PHASE_VAR) == "explode" end, 60, "the host's explosion")
        t.wait(3)
        t.check(gone_or_dead(id), "peer: the copy is dead or gone after the explosion")
        players:SetPeerVar(STAGE_VAR, "gone")
        t.wait(3)
    end,
}

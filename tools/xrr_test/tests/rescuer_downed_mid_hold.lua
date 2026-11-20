-- Host + peer: the rescuer goes down halfway through a rescue hold and is brought back up;
-- afterwards its hands must be free (item-use animations allowed, weapon slots switch, the
-- detector not left pending). Cases: a hold, a hold with the detector out, and a control
-- downed with no hold. Run with -Peer.
-- The peer downs itself and is held there; the host aims at its avatar, presses F through
-- RescueKeyDown, and is downed by health once the first-person rescue clip runs.
local PHASE = "xrr_t_phase"   -- host -> peer: "down" | "end"
local HELD_HP = 0.08          -- under XRR_WND_ENTER_T, above death
local DETECTOR_SLOT = 9

local function peer_entry()
    local players = XrrPlayers()
    for i = 1, players:GetPeerCount() do
        if not players:IsPeerHostAt(i) then
            local obj = level.object_by_id(players:GetPeerLocalIdAt(i))
            if obj then return players:GetPeerNicknameAt(i), obj, i end
        end
    end
end

local function hands_state()
    local det = db.actor:item_in_slot(DETECTOR_SLOT)
    return string.format("hud_motion=%s movekeys_only=%s allow_anim=%s slot=%d det=%s",
        tostring(game.hud_motion_allowed()), tostring(game.only_movekeys_allowed()),
        tostring(actor_effects.allow_animation()), db.actor:active_slot(),
        det and tostring(det:get_state()) or "none")
end

-- Stand 1.2 m from the body and turn the camera onto it; the pick decides, so try a few heights.
local function aim_at(t, av)
    local away = vector():sub(db.actor:position(), av:position())
    away.y = 0
    if away:magnitude() < 0.1 then away = vector():set(1, 0, 0) end
    away:normalize()
    db.actor:set_actor_position(vector():mad(av:position(), away, 1.2))
    t.wait(0.5)
    -- The camera's yaw/pitch sign convention differs from Fvector's HP; try both.
    for _, sign in ipairs({ { -1, -1 }, { -1, 1 }, { 1, -1 }, { 1, 1 } }) do
        for _, up in ipairs({ 0.3, 0.15, 0.5, 0.05, 0.7 }) do
            local eye = device().cam_pos
            local dir = vector():sub(vector():set(av:position().x, av:position().y + up, av:position().z), eye)
            db.actor:set_actor_direction(sign[1] * dir:getH(), sign[2] * dir:getP())
            t.wait(0.5)
            local tgt = level.get_target_obj()
            if tgt and tgt:id() == av:id() and XrrPlayers():RescueKeyDown() then
                t.log(string.format("aimed at +%.2f m, signs %d/%d, dist %.2f",
                    up, sign[1], sign[2], level.get_target_dist()))
                return true
            end
        end
    end
    local tgt = level.get_target_obj()
    t.log("aim miss: target " .. (tgt and tgt:name() or "none"))
    return false
end

-- hold = false is the control: downed and revived with no rescue in progress.
local function scenario(t, av, hold, with_detector)
    local tag = (hold and "hold" or "control") .. (with_detector and " + detector" or "")
    t.cmd("g_god off")
    db.actor:set_health_ex(1)
    db.actor:activate_slot(2)
    t.wait(2)
    if with_detector then
        db.actor:show_detector(true)
        t.wait_until(function()
            local detector = db.actor:item_in_slot(DETECTOR_SLOT)
            return detector and detector:get_state() == 0
        end, 10, "detector out (" .. tag .. ")")
    end
    t.log("before hold [" .. tag .. "]: " .. hands_state())
    local carried = {}
    for _, slot in ipairs({ 2, 3 }) do
        local weapon = db.actor:item_in_slot(slot)
        if weapon then carried[#carried + 1] = { slot = slot, id = weapon:id(), name = weapon:section() } end
    end

    if hold then
        if not aim_at(t, av) then
            t.fail("could not aim at the downed avatar (" .. tag .. ")")
        end
        t.wait_until(function() return not game.hud_motion_allowed() end, 5, "rescue clip running (" .. tag .. ")")
        t.wait(1.2)                                 -- well inside the 3 s hold
        t.log("mid hold [" .. tag .. "]: " .. hands_state())
    end

    db.actor:set_health_ex(HELD_HP)
    t.wait_until(function() return XrrPlayers():IsLocalWounded() end, 10, "host downed (" .. tag .. ")")
    XrrPlayers():RescueKeyUp()                      -- the player lets go of F at some point
    for _ = 1, 30 do
        if db.actor.health > HELD_HP then db.actor:set_health_ex(HELD_HP) end
        t.wait(0.1)
    end
    t.log("downed [" .. tag .. "]: " .. hands_state())

    db.actor:set_health_ex(1)
    t.wait_until(function() return not XrrPlayers():IsLocalWounded() end, 20, "host up (" .. tag .. ")")
    -- Sample 15 s: the weapon is redrawn first, so only a busy tail at the end is a stuck state.
    local up_at, busy_from = time_global(), nil
    local timeline = {}
    while time_global() - up_at < 15000 do
        local free = game.hud_motion_allowed() and actor_effects.allow_animation()
        if free then busy_from = nil elseif not busy_from then busy_from = time_global() - up_at end
        local mark = (free and "F" or "B") .. db.actor:active_slot()
        if #timeline == 0 or not timeline[#timeline]:find(mark, 1, true) then
            timeline[#timeline + 1] = string.format("%d:%s", time_global() - up_at, mark)
        end
        t.wait(0.1)
    end
    t.log(string.format("after revive [%s]: %s | timeline %s", tag, hands_state(), table.concat(timeline, " ")))
    -- Vanilla actor_effects.Update_Impact may drop the active weapon on the downing hit; kept on purpose.
    for _, carried_weapon in ipairs(carried) do
        local weapon = level.object_by_id(carried_weapon.id)
        local par = weapon and weapon:parent()
        if not (par and par:id() == 0) then
            t.log(string.format("slot %d weapon %s dropped (%s): %s", carried_weapon.slot, carried_weapon.name, tag,
                weapon and string.format("on the ground %.1f m away", weapon:position():distance_to(db.actor:position()))
                  or "object gone"))
        end
    end
    t.check(busy_from == nil, "hands free 15 s after revive (" .. tag .. ")",
        "busy since +" .. tostring(busy_from) .. " ms, " .. hands_state())
    if with_detector then
        local detector = db.actor:item_in_slot(DETECTOR_SLOT)
        local st = detector and detector:get_state()
        t.check(st == 0 or st == 3, "detector settled after revive (" .. tag .. ")", hands_state())
    end

    local from = db.actor:active_slot()
    local to
    for _, slot in ipairs({ 1, 2, 3 }) do
        if slot ~= from and db.actor:item_in_slot(slot) then to = slot break end
    end
    if to then
        db.actor:activate_slot(to)
        local stop = time_global() + 6000
        while time_global() < stop and db.actor:active_slot() ~= to do t.wait(0.1) end
        t.check(db.actor:active_slot() == to,
            string.format("weapon slot %d -> %d after revive (%s)", from, to, tag), hands_state())
    end
    if with_detector then
        db.actor:hide_detector(true)
        t.wait(1)
    end
end

return {
    save    = "test_place",
    timeout = 300,

    host = function(t)
        local god, rescue = get_console_cmd(1, "g_god"), get_console_cmd(1, "xrr_rescue")
        t.cmd("g_god off")
        t.cmd("xrr_rescue 1")
        local players = XrrPlayers()
        local nick, av, idx
        t.defer(function()
            if db.actor:alive() then db.actor:set_health_ex(1) end
            if nick then players:SetPeerVarOf(nick, PHASE, "") end
            t.cmd("g_god " .. (god and "on" or "off"))
            t.cmd("xrr_rescue " .. (rescue and "on" or "off"))
        end)
        for _ = 1, 3 do alife_create_item("medkit", db.actor) end
        t.wait_until(function()
            nick, av, idx = peer_entry()
            return av and av:position():distance_to(db.actor:position()) < 30
        end, 120, "the peer's avatar near the host")
        if not db.actor:item_in_slot(DETECTOR_SLOT) then
            alife_create_item("detector_simple", db.actor)
            t.wait(1)
            local det = db.actor:object("detector_simple")
            if det then db.actor:move_to_slot(det, DETECTOR_SLOT) end
            t.wait(1)
        end
        t.check(db.actor:item_in_slot(2) ~= nil or db.actor:item_in_slot(3) ~= nil, "host carries a weapon")

        players:SetPeerVarOf(nick, PHASE, "down")
        t.wait_until(function() return players:IsPeerWoundedAt(idx) end, 30, "the peer downed")
        t.wait(1)

        scenario(t, av, true, false)
        scenario(t, av, true, true)
        scenario(t, av, false, false)

        players:SetPeerVarOf(nick, PHASE, "end")
        t.wait_until(function() return not players:IsPeerWoundedAt(idx) end, 30, "the peer back up")
        t.wait(3)
    end,

    peer = function(t)
        local god = get_console_cmd(1, "g_god")
        t.cmd("g_god off")
        t.defer(function()
            if db.actor:alive() then db.actor:set_health_ex(1) end
            t.cmd("g_god " .. (god and "on" or "off"))
        end)
        local players = XrrPlayers()
        -- The test before may have left this actor far off: the host only waits for it.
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
        while players:GetPeerVar(PHASE) ~= "end" do
            if db.actor:alive() and db.actor.health > HELD_HP then db.actor:set_health_ex(HELD_HP) end
            t.wait(0.1)
        end
        db.actor:set_health_ex(1)
        t.wait(5)
    end,
}

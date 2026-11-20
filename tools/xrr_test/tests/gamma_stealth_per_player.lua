-- GAMMA, host + peer: Stealth Overhaul judges an avatar by its own player
-- (xrr_patch_stealth.script). The host calls get_visible_value for one NPC against the
-- avatar with fixed engine inputs, so only the player-state terms move:
--   host crouching leaves the peer's value alone (and does move the host's own);
--   the peer crouching lowers it; the peer's shot raises it only inside the mod's 0.16 s;
--   the mod's file locals hold the host's values again afterwards.
-- Run: .\test.ps1 -Test tools\xrr_test\tests\gamma_stealth_per_player.lua -Peer -Gamma
local PHASE = "xrr_t_phase"   -- peer -> host: "stand" | "crouch" | "fired"
local ACK   = "xrr_t_ack"     -- host -> peer: the phase it has checked

local function peer_entry()
    local players = XrrPlayers()
    for i = 1, players:GetPeerCount() do
        if not players:IsPeerHostAt(i) then
            local obj = level.object_by_id(players:GetPeerLocalIdAt(i))
            if obj then return players:GetPeerNicknameAt(i), obj end
        end
    end
end

local hold = false
local function tick(t)
    if hold then level.hold_action(bind_to_dik(key_bindings.kCROUCH)) end
    t.wait(0.02)
end

local function wait_ticks(t, sec)
    local stop = time_global() + sec * 1000
    while time_global() < stop do tick(t) end
end

local function crouch(t, on)
    if IsMoveState("mcCrouch") == on then return end
    local dik = bind_to_dik(key_bindings.kCROUCH)
    hold = false
    level.press_action(dik); level.release_action(dik)
    wait_ticks(t, 0.6)
    if on and not IsMoveState("mcCrouch") then hold = true end
    wait_ticks(t, 0.8)
end

local function upvalue(fn, name)
    local i = 1
    while true do
        local upvalue_name, value = debug.getupvalue(fn, i)
        if not upvalue_name then return nil end
        if upvalue_name == name then return value end
        i = i + 1
    end
end

local function close(first, second) return math.abs(first - second) <= 0.02 * math.max(math.abs(first), math.abs(second), 1e-6) end

return {
    save    = "test_place",
    timeout = 300,

    host = function(t)
        if not (stealth_mcm and visual_memory_manager) then t.fail("Stealth Overhaul is not loaded") end
        local vmm = visual_memory_manager
        local players = XrrPlayers()
        local nick, av
        t.wait_until(function() nick, av = peer_entry() return av ~= nil end, 120, "the peer's avatar")

        local npc, best
        for i = 1, 65534 do
            local object = level.object_by_id(i)
            if object and IsStalker(object) and object:alive() and i ~= av:id() then
                local dist_sqr = object:position():distance_to_sqr(av:position())
                if not best or dist_sqr < best then npc, best = object, dist_sqr end
            end
        end
        if not npc then t.fail("no online stalker") end
        local dist = math.sqrt(best)
        t.log(string.format("judging NPC %s at %.0f m", npc:name(), dist))

        -- distance, object_distance and the rest fixed: only the player terms differ.
        local function vis(who)
            return vmm.get_visible_value(npc, who, 0.1, 0.1, 0.5, 1, 0, 150, dist, 0)
        end
        local host_jacket, host_camo = upvalue(vmm.slot_in_out, "jacketmult"), upvalue(vmm.slot_in_out, "get_camo_k")

        -- Counted only: handler order is the callback table's, so the patch's own handler
        -- may not have stamped the shot yet when this one runs.
        local shots = 0
        local function on_fired(avatar) if avatar:id() == av:id() then shots = shots + 1 end end
        RegisterScriptCallback("avatar_on_weapon_fired", on_fired)

        local function at(phase)
            t.wait_until(function() return players:GetPeerVarOf(nick, PHASE) == phase end, 90, "peer " .. phase)
            t.wait(1)
        end

        at("stand")
        local peer_stand, host_stand = vis(av), vis(db.actor)
        crouch(t, true)
        local peer_hc, host_hc = vis(av), vis(db.actor)
        crouch(t, false); hold = false
        t.log(string.format("peer standing %.4f (host crouched %.4f) | host own %.4f (crouched %.4f)",
            peer_stand, peer_hc, host_stand, host_hc))
        t.check(not close(host_stand, host_hc), "the host's crouch moves the host's own value")
        t.check(close(peer_stand, peer_hc), "the host's crouch leaves the peer's value")
        players:SetPeerVarOf(nick, ACK, "stand")

        at("crouch")
        local peer_crouch = vis(av)
        t.log(string.format("peer crouched %.4f", peer_crouch))
        t.check(peer_crouch < peer_stand and not close(peer_crouch, peer_stand),
            "the peer's crouch lowers its value")
        players:SetPeerVarOf(nick, ACK, "crouch")

        local firing
        t.wait_until(function()
            firing = players:GetPeerVarOf(nick, PHASE)
            return firing:find("^firing") ~= nil
        end, 90, "peer firing")
        local silenced = firing == "firing:silenced"
        local peak = 0
        local stop = time_global() + 5000
        while players:GetPeerVarOf(nick, PHASE) ~= "fired" and time_global() < stop do
            peak = math.max(peak, vis(av))
            tick(t)
        end
        t.wait(1)
        local quiet = vis(av)
        t.log(string.format("peer quiet %.4f, peak while firing %.4f, %d shot event(s), %s", quiet, peak,
            shots, silenced and "silenced" or "unsilenced"))
        t.check(shots > 0, "the peer's shot reached the host")
        if silenced then
            t.check(close(peak, quiet), "a peer's silenced shot leaves its value, as the mod's rule")
        else
            t.check(peak > quiet and not close(peak, quiet), "a peer's shot raises its value inside the window")
        end
        players:SetPeerVarOf(nick, ACK, "fired")
        UnregisterScriptCallback("avatar_on_weapon_fired", on_fired)

        t.check(upvalue(vmm.slot_in_out, "jacketmult") == host_jacket
            and upvalue(vmm.slot_in_out, "get_camo_k") == host_camo, "the mod's outfit locals are the host's again")
        t.check(AC_ID == 0 and db.actor:id() == 0, "identity restored")
        local outfit = av:item_in_slot(7)
        t.log("peer outfit " .. (outfit and outfit:section() or "none") .. ", host jacketmult " .. tostring(host_jacket))
        t.wait(3)
        players:SetPeerVarOf(nick, PHASE, "")
        players:SetPeerVarOf(nick, ACK, "")
    end,

    peer = function(t)
        local players = XrrPlayers()
        local function phase(name)
            players:SetPeerVar(PHASE, name)
            local stop = time_global() + 90000
            while players:GetPeerVar(ACK) ~= name and time_global() < stop do tick(t) end
            t.check(players:GetPeerVar(ACK) == name, "host checked " .. name)
        end

        crouch(t, false)
        wait_ticks(t, 1)
        phase("stand")

        crouch(t, true)
        phase("crouch")
        crouch(t, false)
        hold = false
        wait_ticks(t, 1)

        local slot, silenced
        for _, slot_id in ipairs({ 1, 2, 3 }) do
            local it = db.actor:item_in_slot(slot_id)
            t.log("slot " .. slot_id .. ": " .. (it and it:section() or "empty")
                .. (it and IsWeapon(it) and it:weapon_is_silencer() and " (silenced)" or ""))
            if it and IsWeapon(it) and not IsMelee(it) then
                local s_sil = it:weapon_is_silencer()
                if not slot or (silenced and not s_sil) then slot, silenced = slot_id, s_sil end
            end
        end
        if not slot then t.fail("no firearm in slots 1-3") end
        db.actor:activate_slot(slot)
        wait_ticks(t, 3)
        players:SetPeerVar(PHASE, silenced and "firing:silenced" or "firing")
        wait_ticks(t, 1)
        local fire = bind_to_dik(key_bindings.kWPN_FIRE)
        level.press_action(fire)
        wait_ticks(t, 0.3)
        level.release_action(fire)
        wait_ticks(t, 1)
        phase("fired")
        t.wait(2)
    end,
}

-- Host + peer: on the peer, xrr_patch_client's bar_arena_teleport wrapper opens a
-- loadout capture around the vanilla effect. When the effect throws, the capture must
-- close: left open, its alife_create wrapper appends every later section to it. The
-- throw comes from vanilla's first call, before any inventory moves.
local DONE = "xrr_t_act_done"   -- peer -> host: "ok" or what failed

local function peer_nick()
    local p = XrrPlayers()
    for i = 1, p:GetPeerCount() do
        if not p:IsPeerHostAt(i) then return p:GetPeerNicknameAt(i) end
    end
end

-- The capture is a local of xrr_patch_client.apply, reachable only as an upvalue of
-- its wrappers; other patches may wrap those again.
local function find_upvalue(fn, name, depth, seen)
    if type(fn) ~= "function" or depth == 0 or seen[fn] then return false end
    seen[fn] = true
    local i = 1
    while true do
        local n, v = debug.getupvalue(fn, i)
        if not n then return false end
        if n == name then return true, v end
        local found, val = find_upvalue(v, name, depth - 1, seen)
        if found then return true, val end
        i = i + 1
    end
end

local function capture_state()
    local found, v = find_upvalue(xr_effects.bar_arena_teleport, "_capturing", 4, {})
    if not found then found, v = find_upvalue(_G.alife_create, "_capturing", 4, {}) end
    return found, v
end

return {
    save    = "29",
    timeout = 120,

    host = function(t)
        local p = XrrPlayers()
        local nick
        t.wait_until(function() nick = peer_nick(); return nick and nick ~= "" end, 90, "the peer")
        t.wait_until(function() return p:GetPeerVarOf(nick, DONE) ~= "" end, 90, "the peer's verdict")
        t.check(p:GetPeerVarOf(nick, DONE) == "ok", "peer's arena capture closed after a throw",
                p:GetPeerVarOf(nick, DONE))
        p:SetPeerVarOf(nick, DONE, "")
    end,

    peer = function(t)
        local p = XrrPlayers()
        local found, before = capture_state()
        if not found then t.fail("no _capturing upvalue on the peer's arena wrappers") end
        t.check(before == nil, "no arena capture open before the probe", tostring(before))

        -- xrr_patch_common's arena wrapper records the inventory into this peer var.
        local deposit = p:GetPeerVar("arena_deposit")
        local orig_timer = actor_effects.disable_effects_timer
        t.defer(function()
            actor_effects.disable_effects_timer = orig_timer
            p:SetPeerVar("arena_deposit", deposit)
        end)
        actor_effects.disable_effects_timer = function()
            actor_effects.disable_effects_timer = orig_timer
            error("xrr_test: arena effect throws", 0)
        end

        local ok, err = pcall(xr_effects.bar_arena_teleport, db.actor, nil, nil)
        t.check(not ok, "the vanilla arena effect threw", tostring(err))

        -- A peer alife_create with no parent spawns nothing; open, the capture keeps it.
        _G.alife_create("xrr_t_act_probe")
        local _, after = capture_state()
        local verdict = "ok"
        if type(after) == "table" then
            verdict = "capture left open, holding " .. #after .. " section(s)"
        end
        t.check(verdict == "ok", "arena capture closed after the throw", verdict)
        p:SetPeerVar(DONE, verdict)
        t.wait(3)
    end,
}

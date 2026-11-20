-- Host + peer: a peer's alife_release_client despawns a world item on both machines;
-- guaranteed_loot's npc_on_use is unregistered on the peer only; the weather patch's
-- wraps delegate to captured originals, never to themselves.
local ITEM = "xrr_test_item"     -- host -> peer: id of an item spawned beside the host
local GONE = "xrr_test_gone"     -- peer -> host: "ok" or "fail"

local function peer_nick()
    local players = XrrPlayers()
    for i = 1, players:GetPeerCount() do
        if not players:IsPeerHostAt(i) then return players:GetPeerNicknameAt(i) end
    end
end

local function upvalue(fn, name)
    for i = 1, 64 do
        local upvalue_name, value = debug.getupvalue(fn, i)
        if not upvalue_name then return nil end
        if upvalue_name == name then return value end
    end
end

local function npc_on_use_registered()
    -- xrr_callbacks wraps callback_set; the vanilla one is its orig_set.
    local set_fn = axr_main.callback_set
    local intercepts = upvalue(set_fn, "intercepts")
                    or upvalue(upvalue(set_fn, "orig_set") or set_fn, "intercepts")
    local set = intercepts and intercepts["npc_on_use"]
    return set ~= nil and set[guaranteed_loot.npc_on_use] ~= nil, intercepts ~= nil
end

-- Each wrap's captured original must be a function other than the wrap itself.
local function check_weather_wraps(t, methods)
    local surge_class = surge_manager.CSurgeManager
    for field, local_name in pairs(methods) do
        local wrap = surge_class[field]
        local orig = upvalue(wrap, local_name)
        t.check(type(orig) == "function" and orig ~= wrap,
                "surge " .. field .. " wraps a captured original", tostring(orig))
    end
    local sleep_orig = upvalue(xrr_patch_weather.OnSleepBegin, "_orig_sleep_btn")
    t.check(type(sleep_orig) == "function", "OnButtonSleep original captured", tostring(sleep_orig))
end

return {
    save    = "29",
    timeout = 360,

    host = function(t)
        local reg, found = npc_on_use_registered()
        t.check(found, "axr_main registry reachable")
        t.check(reg, "guaranteed_loot npc_on_use registered on the host")

        check_weather_wraps(t, { start = "_orig_surge_start", end_surge = "_orig_surge_stop",
                                 update = "_orig_surge_update" })

        local players = XrrPlayers()
        local nick
        t.wait_until(function() nick = peer_nick(); return nick and nick ~= "" end, 90, "the peer's nickname")

        local pos = db.actor:position()
        local se = alife_create_item("medkit", { vector():set(pos.x + 1, pos.y, pos.z),
                                                 db.actor:level_vertex_id(), db.actor:game_vertex_id() })
        if not se then t.fail("medkit not created") end
        local id = se.id
        t.log("spawned medkit " .. id)
        players:SetPeerVarOf(nick, ITEM, tostring(id))

        t.wait_until(function() return alife_object(id) == nil end, 60, "the host releases the item")
        t.check(alife_object(id) == nil, "item released on the host")
        t.wait_until(function() return players:GetPeerVarOf(nick, GONE) ~= "" end, 60, "the peer's verdict")
        t.check(players:GetPeerVarOf(nick, GONE) == "ok", "item gone on the peer")

        players:SetPeerVarOf(nick, ITEM, "")
        players:SetPeerVarOf(nick, GONE, "")
    end,

    peer = function(t)
        local reg, found = npc_on_use_registered()
        t.check(found, "axr_main registry reachable")
        t.check(not reg, "guaranteed_loot npc_on_use unregistered on the peer")

        check_weather_wraps(t, { start = "_orig_surge_start", update = "_orig_surge_update",
                                 new_surge_time = "_orig_surge_newt" })

        local players = XrrPlayers()
        t.wait_until(function() return players:GetPeerVar(ITEM) ~= "" end, 90, "the host's item")
        local id = tonumber(players:GetPeerVar(ITEM))
        t.wait_until(function() return level.object_by_id(id) ~= nil end, 30, "the item online here")

        alife_release_client_id(id)
        t.wait_until(function() return level.object_by_id(id) == nil and alife_object(id) == nil end,
                     30, "the item gone here")
        local gone = level.object_by_id(id) == nil and alife_object(id) == nil
        t.check(gone, "item gone on the peer")
        players:SetPeerVar(GONE, gone and "ok" or "fail")
        t.wait(3)
    end,
}

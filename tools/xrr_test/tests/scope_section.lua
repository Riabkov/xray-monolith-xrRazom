-- Host + peer (-Peer): a scope crosses by section, not by its index in the scope list. Each
-- machine rewrites wpn_sks's scopes_sect in memory to the same two entries in opposite orders
-- before any test gun loads, so the scope_k98 optic is index 1 on the host and 0 on the peer.
--   box     the host attaches it to an SKS in its box; the peer's copy shows the same optic
--   host    the host attaches it to the SKS it holds drawn; the peer's copy shows it
--   gift    the host gives the peer an SKS already scoped; the peer's copy, spawned offline from the
--           snapshot, shows the optic from its first frame and its take does not flip the host's copy
--   peer    the peer attaches it to an SKS the host gave it; the avatar's copy shows it
-- Not covered: the online-edge consume (xrr_take_pending_scope). The gift's bake already writes the
-- peer's own index into the spawn packet, and only a scope stated while the peer's copy is offline
-- with an upgraded modular gun or a stale blob would tell the two apart.
local PHASE  = "xrr_t_ssec_phase"     -- host -> peer: "<name>|<payload>"
local RESULT = "xrr_t_ssec_result"    -- peer -> host: "<name>|ok" or "<name>|<what failed>"
local GUN = "wpn_sks"
local BOX = "inventory_box"
local LIST_KEY = "scopes_sect"
local OWN_ENTRY, OTHER_ENTRY = "scope_sks", "scope_k98"
-- No spaces: CInifile::w_string strips them, and the checks compare the stored text.
local HOST_ORDER = OWN_ENTRY .. "," .. OTHER_ENTRY
local PEER_ORDER = OTHER_ENTRY .. "," .. OWN_ENTRY

local function obj(id) return id and level.object_by_id(id) end

local function parent_of(id)
    local se = id and alife_object(id)
    return se and se.parent_id
end

local function parent_id(id)
    local object = obj(id)
    local parent = object and object:parent()
    return parent and parent:id()
end

local function held_by_actor(id) return parent_id(id) == db.actor:id() end

-- The scope list in force for guns loaded from now on. pSettings refuses writes and
-- overwriting an existing key unless both flags are lifted; they are put back at once.
local function set_scope_list(list)
    ini_sys:set_readonly(false)
    ini_sys:set_override_names(true)
    ini_sys:w_string(GUN, LIST_KEY, list, "")
    ini_sys:set_override_names(false)
    ini_sys:set_readonly(true)
end

local function scope_list() return ini_sys:r_string_ex(GUN, LIST_KEY) end

local function optic_of(entry) return ini_sys:r_string_ex(entry, "scope_name") end

-- "<attached>/<optic>" of this machine's copy.
local function scope_state(id)
    local object = obj(id)
    local weapon = object and object:cast_Weapon()
    if not weapon then return "no copy" end
    return tostring(weapon:IsScopeAttached()) .. "/" .. tostring(weapon:GetScopeName())
end

local function weapon_slot() return (ini_sys:r_float_ex(GUN, "slot") or 2) + 1 end

-- The inventory UI's own order: the occupant to the ruck, then the gun into the slot, drawn.
local function equip(t, id)
    local actor = db.actor
    local slot = weapon_slot()
    local occupant = actor:item_in_slot(slot)
    local previous = occupant and occupant:id()
    if occupant then actor:move_to_ruck(occupant) end
    actor:move_to_slot(obj(id), slot)
    actor:activate_slot(slot)
    t.wait_until(function()
        local active = actor:active_item()
        return active ~= nil and active:id() == id
    end, 15, "the " .. GUN .. " drawn")
    return previous
end

local function unequip(id, previous)
    local actor = db.actor
    local slot = weapon_slot()
    actor:activate_slot(0)
    if obj(id) and held_by_actor(id) then actor:move_to_ruck(obj(id)) end
    if previous and obj(previous) and held_by_actor(previous) then actor:move_to_slot(obj(previous), slot) end
end

local function peer_slot()
    local players = XrrPlayers()
    for i = 1, players:GetPeerCount() do
        if not players:IsPeerHostAt(i) then
            return players:GetPeerNicknameAt(i), players:GetPeerNetidAt(i), players:GetPeerLocalIdAt(i)
        end
    end
end

local function host_avatar()
    local players = XrrPlayers()
    for i = 1, players:GetPeerCount() do
        if players:IsPeerHostAt(i) then return players:GetPeerLocalIdAt(i) end
    end
end

local function split_ids(text)
    local ids = {}
    for digits in (text or ""):gmatch("%d+") do ids[#ids + 1] = tonumber(digits) end
    return ids
end

local function holds_within(t, cond, sec, what)
    local from = time_global()
    local held = false
    t.wait_until(function()
        held = cond()
        return held or time_global() - from >= sec * 1000
    end, sec + 5, what)
    return held
end

-- Host

local function host_phase(t, nick, name, payload, timeout)
    local players = XrrPlayers()
    players:SetPeerVarOf(nick, RESULT, "")
    players:SetPeerVarOf(nick, PHASE, name .. "|" .. (payload or ""))
    t.wait_until(function()
        return players:GetPeerVarOf(nick, RESULT):find("^" .. name .. "|") ~= nil
    end, timeout or 90, "the peer's verdict on " .. name)
    local verdict = players:GetPeerVarOf(nick, RESULT)
    t.check(verdict == name .. "|ok", "peer: " .. name, verdict)
end

local function make_item(t, section, parent)
    local se = alife_create_item(section, parent)
    if not se then t.fail(section .. " not created") end
    return se.id
end

-- Peer

local function peer_wait_phase(t, name, timeout)
    local payload
    t.wait_until(function()
        local phase_name, rest = XrrPlayers():GetPeerVar(PHASE):match("^([^|]+)|(.*)$")
        if phase_name == name then payload = rest return true end
        return false
    end, timeout or 180, "the host's " .. name .. " phase")
    return payload
end

local function peer_report(name, bad)
    XrrPlayers():SetPeerVar(RESULT, name .. "|" .. (#bad == 0 and "ok" or table.concat(bad, "; ")))
end

local function expect(t, bad, cond, name, detail)
    if not t.check(cond, name, detail) then bad[#bad + 1] = name .. " " .. tostring(detail) end
end

local function check_config(t)
    if not (ini_sys:line_exist(GUN, LIST_KEY) and ini_sys:r_float_ex(GUN, "scope_status") == 2) then
        t.fail(GUN .. " has no attachable scope list in this config")
    end
    local own, other = optic_of(OWN_ENTRY), optic_of(OTHER_ENTRY)
    if not (own and other and own ~= other) then
        t.fail(string.format("%s and %s must name two optics: %s, %s", OWN_ENTRY, OTHER_ENTRY, tostring(own), tostring(other)))
    end
    return other
end

return {
    save    = "test_place",
    timeout = 480,

    host = function(t)
        local players = XrrPlayers()
        local nick, netid, avatar
        local original
        local spawned = {}
        local box, previous, held_gun
        t.defer(function()
            if held_gun then unequip(held_gun, previous) end
            for _, id in ipairs(spawned) do
                local se = alife_object(id)
                if se and (parent_of(id) == db.actor:id() or players:IsPlayerDummy(parent_of(id) or 65535)
                           or parent_of(id) == box) then
                    alife_release_id(id)
                end
            end
            if box and alife_object(box) and alife_object(box):section_name() == BOX then alife_release_id(box) end
            if original then set_scope_list(original) end
            if nick then
                players:SetPeerVarOf(nick, PHASE, "")
                players:SetPeerVarOf(nick, RESULT, "")
            end
        end)
        local optic = check_config(t)
        t.wait_until(function()
            nick, netid, avatar = peer_slot()
            local object = obj(avatar)
            return object and t.flat_distance(object:position(), db.actor:position()) < 15
        end, 120, "the peer's avatar next to the host")
        t.clear_hostiles()

        -- Both lists rewritten before the first test gun exists on either machine.
        original = scope_list()
        host_phase(t, nick, "order", PEER_ORDER)
        set_scope_list(HOST_ORDER)
        t.check(scope_list() == HOST_ORDER, "host: the scope list rewritten", scope_list())
        t.log("host " .. LIST_KEY .. ": " .. scope_list() .. "; peer: " .. PEER_ORDER .. "; optic " .. optic)

        -- box
        local actor = db.actor
        local pos = actor:position()
        local box_se = alife_create(BOX, vector():set(pos.x + 1.5, pos.y, pos.z), actor:level_vertex_id(), actor:game_vertex_id())
        if not box_se then t.fail("box not created") end
        box = box_se.id
        local box_gun = make_item(t, GUN, box_se)
        local box_scope = make_item(t, optic, actor)
        spawned[#spawned + 1] = box_gun
        spawned[#spawned + 1] = box_scope
        t.wait_until(function() return obj(box_gun) and held_by_actor(box_scope) end, 30, "the box gun and its optic")
        host_phase(t, nick, "box_ready", box .. "," .. box_gun)
        obj(box_gun):weapon_addon_attach(obj(box_scope))
        t.check(scope_state(box_gun) == "true/" .. optic, "host: the box gun took the optic", scope_state(box_gun))
        host_phase(t, nick, "box_check", tostring(box_gun), 60)

        -- host
        held_gun = make_item(t, GUN, actor)
        local held_scope = make_item(t, optic, actor)
        spawned[#spawned + 1] = held_gun
        spawned[#spawned + 1] = held_scope
        t.wait_until(function() return held_by_actor(held_gun) and held_by_actor(held_scope) end, 15, "the held gun and its optic")
        previous = equip(t, held_gun)
        host_phase(t, nick, "host_ready", tostring(held_gun))
        obj(held_gun):weapon_addon_attach(obj(held_scope))
        t.check(scope_state(held_gun) == "true/" .. optic, "host: the held gun took the optic", scope_state(held_gun))
        host_phase(t, nick, "host_check", tostring(held_gun), 60)
        unequip(held_gun, previous)
        held_gun, previous = nil, nil

        -- gift
        local gift_gun = make_item(t, GUN, actor)
        local gift_scope = make_item(t, optic, actor)
        spawned[#spawned + 1] = gift_gun
        spawned[#spawned + 1] = gift_scope
        t.wait_until(function() return held_by_actor(gift_gun) and held_by_actor(gift_scope) end, 15, "the gift gun and its optic")
        obj(gift_gun):weapon_addon_attach(obj(gift_scope))
        t.check(scope_state(gift_gun) == "true/" .. optic, "host: the gift gun took the optic", scope_state(gift_gun))
        host_phase(t, nick, "gift_ready", tostring(gift_gun))
        players:SendGiveItem(netid, gift_gun)
        t.wait_until(function() return parent_of(gift_gun) == avatar end, 15, "the gift gun in the avatar")
        host_phase(t, nick, "gift_check", tostring(gift_gun), 60)
        -- The peer's take reports its copy's scope back: a wrong index there would flip this one.
        local changed = holds_within(t, function() return scope_state(gift_gun) ~= "true/" .. optic end, 5,
            "the avatar's gift copy changing optic")
        t.check(not changed, "gift: the avatar's copy keeps the optic", scope_state(gift_gun))

        -- peer
        local peer_gun = make_item(t, GUN, actor)
        local peer_scope = make_item(t, optic, actor)
        spawned[#spawned + 1] = peer_gun
        spawned[#spawned + 1] = peer_scope
        t.wait_until(function() return held_by_actor(peer_gun) and held_by_actor(peer_scope) end, 15, "the gift gun and its optic")
        players:SendGiveItem(netid, peer_gun)
        players:SendGiveItem(netid, peer_scope)
        t.wait_until(function() return parent_of(peer_gun) == avatar and parent_of(peer_scope) == avatar end, 15,
            "the gun and the optic in the avatar")
        host_phase(t, nick, "peer_attach", peer_gun .. "," .. peer_scope, 60)
        local shown = holds_within(t, function() return scope_state(peer_gun) == "true/" .. optic end, 15,
            "the avatar's copy with the optic")
        t.check(shown, "peer -> host: the avatar's copy shows the optic the peer attached", scope_state(peer_gun))
        local active = obj(avatar) and obj(avatar):active_item()
        t.log("avatar active item: " .. (active and tostring(active:id()) or "none") .. ", the gun " .. peer_gun)
        host_phase(t, nick, "restore", "", 60)
    end,

    peer = function(t)
        local original
        local previous, own_gun
        t.defer(function()
            if own_gun then unequip(own_gun, previous) end
            if original then set_scope_list(original) end
        end)
        local optic = check_config(t)
        local host_avatar_id = host_avatar()
        t.check(host_avatar_id ~= nil, "host avatar found", tostring(host_avatar_id))
        t.cmd("xrr_goto " .. host_avatar_id)

        local order = peer_wait_phase(t, "order")
        original = scope_list()
        set_scope_list(order)
        local bad = {}
        expect(t, bad, scope_list() == PEER_ORDER, "peer: the scope list rewritten", scope_list())
        peer_report("order", bad)

        -- box
        local ids = split_ids(peer_wait_phase(t, "box_ready"))
        local box, box_gun = ids[1], ids[2]
        bad = {}
        expect(t, bad, holds_within(t, function() return parent_id(box_gun) == box end, 30, "the box gun here"),
            "box: the gun is in our box at the host's id", tostring(parent_id(box_gun)))
        expect(t, bad, scope_state(box_gun):find("^false/") ~= nil, "box: no optic yet", scope_state(box_gun))
        peer_report("box_ready", bad)
        peer_wait_phase(t, "box_check")
        bad = {}
        local shown = holds_within(t, function() return scope_state(box_gun) == "true/" .. optic end, 15, "the box gun's optic")
        expect(t, bad, shown, "host -> peer, box: the same optic here", scope_state(box_gun))
        peer_report("box_check", bad)

        -- host
        local host_gun = tonumber(peer_wait_phase(t, "host_ready"))
        bad = {}
        local drawn = holds_within(t, function()
            local host_av = obj(host_avatar())
            local active = host_av and host_av:active_item()
            return active ~= nil and active:id() == host_gun
        end, 20, "the host's avatar drawing the gun")
        expect(t, bad, drawn, "host: its avatar draws the gun here", tostring(host_gun))
        peer_report("host_ready", bad)
        peer_wait_phase(t, "host_check")
        bad = {}
        shown = holds_within(t, function() return scope_state(host_gun) == "true/" .. optic end, 15, "the held gun's optic")
        expect(t, bad, shown, "host -> peer, held: the same optic on the host's avatar here", scope_state(host_gun))
        peer_report("host_check", bad)

        -- gift
        local gift_gun = tonumber(peer_wait_phase(t, "gift_ready"))
        -- A copy already here takes the move-and-refresh path, which never reaches net_Spawn.
        t.log("gift: a copy here before the give: " .. tostring(obj(gift_gun) ~= nil))
        peer_report("gift_ready", {})
        bad = {}
        local first_seen
        local arrived = holds_within(t, function()
            if held_by_actor(gift_gun) then first_seen = scope_state(gift_gun) end
            return first_seen ~= nil
        end, 20, "the gift gun here")
        expect(t, bad, arrived, "gift: the gun reached our inventory", tostring(gift_gun))
        expect(t, bad, first_seen == "true/" .. optic, "gift: our copy shows the optic when first seen", tostring(first_seen))
        peer_wait_phase(t, "gift_check")
        expect(t, bad, scope_state(gift_gun) == "true/" .. optic, "gift: our copy still shows the optic", scope_state(gift_gun))
        peer_report("gift_check", bad)

        -- peer
        ids = split_ids(peer_wait_phase(t, "peer_attach"))
        own_gun = ids[1]
        local own_scope = ids[2]
        bad = {}
        local arrived = holds_within(t, function() return held_by_actor(own_gun) and held_by_actor(own_scope) end, 20,
            "the gun and the optic here")
        expect(t, bad, arrived, "peer: the gun and the optic reached our inventory", tostring(own_gun))
        if arrived then
            previous = equip(t, own_gun)
            obj(own_gun):weapon_addon_attach(obj(own_scope))
            expect(t, bad, scope_state(own_gun) == "true/" .. optic, "peer: our gun took the optic", scope_state(own_gun))
        end
        peer_report("peer_attach", bad)
        peer_wait_phase(t, "restore")
        unequip(own_gun, previous)
        own_gun, previous = nil, nil
        peer_report("restore", {})
        t.wait(3)
    end,
}

-- GAMMA host + peer (-Gamma -Peer): a peer's pickup of a fixture whose linked box
-- is stocked is refused on the peer and, when forced past it, on the host; the
-- artefact stays in the box, not on the host's player. Emptied, the pickup gifts the
-- item to the peer and the host releases fixture and box. Harvester (Gadgets, freed
-- by the mod's net_destroy) and stove (Expansion, freed by xrRazom).
local PHASE = "xrr_test_phase"    -- host -> peer: "<step>|<fixture id>|<box id>|<item section>"
local ACK   = "xrr_test_ack"      -- peer -> host: the step it finished
local ART   = "af_medusa"

local FIXTURES = {
    { sec = "placeable_artifact_harvester", verb = "hf:harvester_stash", key = "xrr_harv_stash_id" },
    -- stove2: stove1 has no integrated_storage.
    { sec = "placeable_stove2",             verb = "hf:stove_stash",     key = "xrr_stove_stash_id" },
}

local function peer_nick()
    local players = XrrPlayers()
    for i = 1, players:GetPeerCount() do
        if not players:IsPeerHostAt(i) then return players:GetPeerNicknameAt(i) end
    end
end

local function count_item(sec)
    local count = 0
    db.actor:iterate_inventory(function(_, item) if item:section() == sec then count = count + 1 end end)
    return count
end

local function box_items(box)
    local ids = {}
    box:iterate_inventory_box(function(_, item) ids[#ids + 1] = item:id() end)
    return ids
end

-- Sends are counted, not made.
local function count_sends(fn)
    local count = 0
    local real = _G.XrrWorld
    _G.XrrWorld = function() return { SendUseIntent = function() count = count + 1 end } end
    local ok, err = pcall(fn)
    _G.XrrWorld = real
    if not ok then error(err, 0) end
    return count
end

local function host_fixture(t, fx, phase)
    local pos = db.actor:position():add(db.actor:direction():mul(2))
    local id = placeable_furniture.create_object(fx.sec, pos, nil,
        db.actor:level_vertex_id(), db.actor:game_vertex_id())
    if not id then return t.fail(fx.sec .. ": create_object returned nil") end
    t.wait_until(function() return level.object_by_id(id) ~= nil end, 15, fx.sec .. " online")

    _G.OnWorldUseIntent(fx.verb, id, 1, "", "0")
    local box_id
    t.wait_until(function()
        box_id = se_load_var(id, nil, fx.key)
        return box_id and level.object_by_id(box_id) ~= nil
    end, 15, fx.sec .. " box")
    alife_create_item(ART, level.object_by_id(box_id))
    t.wait_until(function() return #box_items(level.object_by_id(box_id)) > 0 end, 10, "the artefact in the box")
    local host_art = count_item(ART)
    local item_sec = ini_sys:r_string_ex(fx.sec, "item_section")

    phase("stocked|" .. id .. "|" .. box_id .. "|" .. item_sec, "stocked")
    t.wait(4)
    local box = level.object_by_id(box_id)
    t.check(alife_object(id) ~= nil, fx.sec .. ": stocked fixture not picked up")
    t.check(box and #box_items(box) > 0, fx.sec .. ": artefact still in the box")
    t.check(count_item(ART) == host_art, fx.sec .. ": artefact not moved to the host's player",
            string.format("before=%d now=%d", host_art, count_item(ART)))

    for _, item_id in ipairs(box and box_items(box) or {}) do alife_release_id(item_id) end
    t.wait_until(function()
        local found_box = level.object_by_id(box_id)
        return found_box and found_box:is_inv_box_empty()
    end, 10, "the box emptied")

    phase("emptied|" .. id .. "|" .. box_id .. "|" .. item_sec, "picked")
    t.wait_until(function() return alife_object(id) == nil end, 15, fx.sec .. " released")
    t.wait(2)
    local se_box = alife_object(box_id)
    t.check(not (se_box and IsInvbox(nil, se_box:clsid())), fx.sec .. ": its box is released too")
    if fx.verb == "hf:stove_stash" then
        local stashes = alife_storage_manager.get_state().stove_stashes
        t.check(not (stashes and stashes[id]), "the stove's link is cleared")
    end
end

local function peer_fixture(t, wait_phase, ack)
    local step, id, box_id, item_sec = wait_phase("stocked")
    t.wait_until(function()
        local found_box = level.object_by_id(box_id)
        return found_box and not found_box:is_inv_box_empty()
    end, 30, "the stocked box on the peer")

    -- The radial / hold-F entry: a subclass's copied pickup never sees the base wrap.
    t.wait_until(function() return bind_hf_base.get_wrapper(id) ~= nil end, 15,
                 "the fixture's binder wrapper on the peer")
    local sent = count_sends(function() placeable_furniture.pickup_obj(level.object_by_id(id)) end)
    t.check(sent == 0, "peer refuses a stocked pickup", "sends " .. sent)

    -- Past the peer's check: the host's must hold on its own.
    xrr_use_intent.request{ verb = "hf:pickup", obj_id = id, state = true }
    ack("stocked")

    local before = count_item(item_sec)
    wait_phase("emptied")
    t.wait_until(function()
        local found_box = level.object_by_id(box_id)
        return not found_box or found_box:is_inv_box_empty()
    end, 20, "the emptied box on the peer")
    placeable_furniture.pickup_obj(level.object_by_id(id))
    t.wait_until(function() return count_item(item_sec) == before + 1 end, 20, "the gifted " .. item_sec)
    ack("picked")
end

return {
    save    = "test_place",
    timeout = 420,

    host = function(t)
        local players = XrrPlayers()
        local nick
        t.wait_until(function() nick = peer_nick(); return nick and nick ~= "" end, 120, "the peer")
        local function phase(value, step)
            players:SetPeerVarOf(nick, PHASE, value)
            t.wait_until(function() return players:GetPeerVarOf(nick, ACK) == step end, 90, "peer ack " .. step)
        end
        for _, fx in ipairs(FIXTURES) do
            t.log("fixture " .. fx.sec)
            host_fixture(t, fx, phase)
        end
        phase("end|0|0|", "end")
        players:SetPeerVarOf(nick, PHASE, "")
        players:SetPeerVarOf(nick, ACK, "")
    end,

    peer = function(t)
        local players = XrrPlayers()
        local function wait_phase(step)
            local parts
            t.wait_until(function()
                parts = str_explode(players:GetPeerVar(PHASE) or "", "|", true)
                return parts[1] == step
            end, 150, "phase " .. step)
            return parts[1], tonumber(parts[2]), tonumber(parts[3]), parts[4]
        end
        local function ack(step) players:SetPeerVar(ACK, step) end
        for _ = 1, #FIXTURES do peer_fixture(t, wait_phase, ack) end
        wait_phase("end")
        ack("end")
    end,
}

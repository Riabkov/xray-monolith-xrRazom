-- GAMMA host + peer (-Gamma -Peer): a plain degradable item's condition and a
-- multi-use item's uses survive a host save load onto the joining peer. Both live in
-- vanilla's m_data tables (bind_item item_condition / item_uses, item_device
-- dev_condition), not on the CSE. A near box is online at the save, a far box offline;
-- each holds a swiss knife, a detector and a multi-use item. After the load the cut's
-- log line must count re-baked conditions, and the peer must read the host's values.
local SAVE   = "xrr_test_offline_items"
local PHASE  = "xrr_t_offline_phase"   -- host actor pstor, "saved" inside the test save
local IDS    = "xrr_t_offline_ids"     -- host actor pstor, the ids to check
local MULTIS = { "vodka", "bandage", "medkit", "bread" }
local TOL    = 0.01

-- Per box: knife condition, detector condition, multi-use uses.
local WANT = { near = { 0.37, 0.42, 1 }, far = { 0.33, 0.44, 1 } }

local function peer_nick_and_avatar()
    local players = XrrPlayers()
    for i = 1, players:GetPeerCount() do
        if not players:IsPeerHostAt(i) then
            return players:GetPeerNicknameAt(i), players:GetPeerLocalIdAt(i)
        end
    end
end

local function multi_section()
    for _, section in ipairs(MULTIS) do
        if ini_sys:section_exist(section) and (ini_sys:r_float_ex(section, "max_uses") or 1) >= 2 then return section end
    end
end

-- A vertex beyond the switch radius, or nil.
local function far_spot(min_d)
    local pos = db.actor:position()
    for _, radius in ipairs({ 450, 350, 260 }) do
        for i = 0, 15 do
            local ang = i * math.pi / 8
            local lv = level.vertex_id(vector():set(pos.x + radius * math.cos(ang), pos.y, pos.z + radius * math.sin(ang)))
            if lv and lv < 4294967295 then
                local vp = level.vertex_position(lv)
                if vp:distance_to(pos) > min_d then return vp, lv end
            end
        end
    end
end

local function rebaked_in_log(t)
    flush()
    t.wait(1)
    local file = io.open(getFS():update_path("$logs$", "xray_" .. (os.getenv("USERNAME") or user_name()) .. ".log"), "r")
    if not file then return -1 end
    local count = -1
    for line in file:lines() do
        local line_count = tonumber(line:match("(%d+) stale item conditions re%-baked"))
        if line_count then count = line_count end   -- the last cut: this load's
    end
    file:close()
    return count
end

local function fill_near(t, multi)
    local pos = db.actor:position()
    local box = alife_create("inventory_box", vector():set(pos.x + 1.5, pos.y, pos.z),
                             db.actor:level_vertex_id(), db.actor:game_vertex_id())
    if not box then t.fail("near box not created") end
    local ids = {}
    for i, sec in ipairs({ "swiss_knife", "detector_simple", multi }) do
        local se = alife_create_item(sec, box)
        if not se then t.fail(sec .. " not created in the near box") end
        ids[i] = se.id
    end
    t.wait_until(function()
        for _, id in ipairs(ids) do if not level.object_by_id(id) then return false end end
        return true
    end, 30, "the near box's items online")
    level.object_by_id(ids[1]):set_condition(WANT.near[1])
    level.object_by_id(ids[2]):set_condition(WANT.near[2])
    level.object_by_id(ids[3]):set_remaining_uses(WANT.near[3])
    return ids
end

-- The state of an item that was used online and then went offline: the CSE keeps
-- its spawn values, the tables the real ones.
local function fill_far(t, multi)
    local pos, lv = far_spot(200)
    if not pos then t.log("no far vertex on this level — far box skipped"); return nil end
    local box = alife_create("inventory_box", pos, lv, db.actor:game_vertex_id())
    if not box then t.fail("far box not created") end
    local ids = {}
    for i, sec in ipairs({ "swiss_knife", "detector_simple", multi }) do
        local se = alife_create_item(sec, box)
        if not se then t.fail(sec .. " not created in the far box") end
        ids[i] = se.id
    end
    t.wait(3)
    local bse = alife_object(box.id)
    t.check(bse and not bse.online, "the far box is offline", tostring(bse and bse.online))
    bind_item.item_condition[ids[1]]   = WANT.far[1]
    item_device.dev_condition[ids[2]]  = WANT.far[2]
    bind_item.item_uses[ids[3]]        = WANT.far[3]
    return ids
end

local function near(first, second) return first and second and math.abs(first - second) <= TOL end

local function read_state(id)
    local obj = level.object_by_id(id)
    local se  = alife_object(id)
    local cond = obj and obj:condition() or (se and se.condition)
    local uses = obj and obj:get_remaining_uses()
    if not uses then
        local remaining = alife_storage_manager.get_state().item_remaining_uses
        uses = remaining and remaining[id]
    end
    return cond, uses, obj ~= nil
end

return {
    save         = "test_place",
    timeout      = 600,
    join_timeout = 400,
    reloads      = true,

    host = function(t)
        local players = XrrPlayers()
        local nick, avatar
        t.wait_until(function()
            nick, avatar = peer_nick_and_avatar()
            return nick and nick ~= "" and level.object_by_id(avatar)
        end, 180, "the peer's avatar")

        if load_var(db.actor, PHASE) ~= "saved" then
            -- The host counts the peer joined before its world is live, and a save
            -- load is refused until it is.
            t.wait_until(function() return players:GetPeerVarOf(nick, "live") == "1" end, 180, "the peer live")
            if not (bind_item.item_condition and bind_item.item_uses and item_device.dev_condition) then
                t.fail("bind_item / item_device tables not unlocalized")
            end
            local multi = multi_section()
            if not multi then t.fail("no multi-use section among " .. table.concat(MULTIS, ",")) end
            t.log("multi-use section: " .. multi)
            local near_ids = fill_near(t, multi)
            local far_ids = fill_far(t, multi)
            t.wait(4)   -- binders write the near items' tables on update
            save_var(db.actor, IDS, table.concat(near_ids, ",") .. ";" .. (far_ids and table.concat(far_ids, ",") or ""))
            save_var(db.actor, PHASE, "saved")
            for _, key in ipairs({ "live", "verdict" }) do players:SetPeerVarOf(nick, key, "") end
            t.cmd("save " .. SAVE)
            t.log("loading " .. SAVE)
            t.cmd("load " .. SAVE)
            t.wait(1e6)   -- this VM dies with the load
        end

        t.wait_until(function() return players:GetPeerVarOf(nick, "live") == "1" end, 300, "the peer live again")
        local rebaked = rebaked_in_log(t)
        t.check(rebaked >= 2, "the load's cut re-baked stale conditions", tostring(rebaked))

        players:SetPeerVarOf(nick, "ids", load_var(db.actor, IDS))
        t.wait_until(function() return players:GetPeerVarOf(nick, "verdict") ~= "" end, 120, "the peer's verdict")
        local verdict = players:GetPeerVarOf(nick, "verdict")
        t.check(verdict == "ok", "the peer reads the host's condition and uses", verdict)
        save_var(db.actor, PHASE, nil)
        save_var(db.actor, IDS, nil)
        for _, key in ipairs({ "ids", "verdict" }) do players:SetPeerVarOf(nick, key, "") end
    end,

    peer = function(t)
        local players = XrrPlayers()
        players:SetPeerVar("live", "1")
        -- First run: the host loads and this VM dies with the DETACH before ids arrive.
        t.wait_until(function() return players:GetPeerVar("ids") ~= "" end, 500, "the host's ids")
        t.wait_until(xrr_item_mdata_ready, 60, "this machine's ItemMData prime")
        t.wait(8)   -- the cut's deferred riders flush once the world settles

        local n_s, f_s = players:GetPeerVar("ids"):match("^([^;]*);(.*)$")
        local bad = {}
        for name, ids_text in pairs({ near = n_s, far = f_s }) do
            if ids_text and ids_text ~= "" then
                local ids = {}
                for id in ids_text:gmatch("%d+") do ids[#ids + 1] = tonumber(id) end
                local want = WANT[name]
                local c1, _, live1 = read_state(ids[1])
                local c2, _, live2 = read_state(ids[2])
                local _, u3, live3 = read_state(ids[3])
                t.log(string.format("%s: knife %s (%s), detector %s (%s), uses %s (%s)", name,
                    tostring(c1), live1 and "live" or "cse", tostring(c2), live2 and "live" or "cse",
                    tostring(u3), live3 and "live" or "rider"))
                if not near(c1, want[1]) then bad[#bad + 1] = name .. " knife " .. tostring(c1) end
                if not near(c2, want[2]) then bad[#bad + 1] = name .. " detector " .. tostring(c2) end
                if u3 ~= want[3] then bad[#bad + 1] = name .. " uses " .. tostring(u3) end
            end
        end
        local verdict = #bad == 0 and "ok" or table.concat(bad, "; ")
        t.check(verdict == "ok", "host condition and uses on the peer", verdict)
        players:SetPeerVar("verdict", verdict)
        t.wait(3)
    end,
}

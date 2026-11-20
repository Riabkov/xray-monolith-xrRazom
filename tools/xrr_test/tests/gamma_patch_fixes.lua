-- GAMMA host + peer (-Gamma -Peer): the peer's world entry runs no first-run release
-- sweep, Fair Fast Travel's per-player state rides the peer m_data and its zone table
-- does not, a nil "Use" is refused instead of crashing, the taskboard shows a
-- mechanic task's job text, and a peer nap runs the sleep mod's own callback without
-- asking for a clock change. Leaves the peer napped once (actor_on_sleep fires) and
-- every mod's load_state re-run. The pba WorstEnemy rule is checked by hand.
local MECHANIC_TASK = "zat_a2_stalker_mechanic_task_1"

-- flush() only asks the logger thread; the wait lets it write before the read.
local function log_lines(t)
    flush()
    t.wait(1)
    local path = getFS():update_path("$logs$", "xray_" .. (os.getenv("USERNAME") or user_name()) .. ".log")
    local file, err = io.open(path, "r")
    if not file then
        t.log("cannot read " .. tostring(path) .. ": " .. tostring(err))
        return {}
    end
    local out = {}
    for line in file:lines() do out[#out + 1] = line end
    file:close()
    return out
end

local function matching(lines, from, needle)
    local hits = {}
    for i = from + 1, #lines do
        if lines[i]:find(needle, 1, true) then hits[#hits + 1] = lines[i] end
    end
    return hits
end

local function test_nil_use(t)
    local ok, ret = pcall(_G.CInventory__eat, nil)
    t.check(ok and ret == false, "a nil Use is refused", tostring(ok) .. "/" .. tostring(ret))
end

local function test_world_entry(t)
    local state = alife_storage_manager.get_state()
    -- Each scan sets its flag when it runs.
    t.check(state.duty_medic_fix == nil, "ZCP's bar medic scan did not run")
    t.check(state.darkscape_phys_fix == nil, "ZCP's Darkscape scan did not run")
    local lines = log_lines(t)
    local refused = matching(lines, 0, "![xrRazom][release]")
    t.check(#refused == 0, "the world entry asked for no release the host owns",
            table.concat(refused, " | "))
    local sniper = matching(lines, 0, "Deleted a problematic sniper")
    t.check(#sniper == 0, "Snipers Remover's sweep is muted", table.concat(sniper, " | "))
end

local function test_fast_travel_mdata(t)
    local ft = game_fast_travel
    if not ft then return t.log("Fair Fast Travel absent, skipped") end
    xrr_peer_mdata_prime()
    local fts = alife_storage_manager.get_state().fast_travel_system
    if not fts then return t.fail("save_state wrote no fast_travel_system") end
    local found = ft.locations_found or 0

    xrr_peer_mdata_apply({ fast_travel_system = {
        locations_found = found + 2,
        cooldowns = fts.cooldowns,
        spawned_travel_zones = { xrr_test_zone = { id = 1, loc = "x" } },
    } })
    t.check(ft.locations_found == found + 2, "the restored count reaches the mod",
            tostring(ft.locations_found))
    t.check(not (ft.spawned_travel_zones or {}).xrr_test_zone,
            "the host's zone table is not restored onto the peer")
    ft.locations_found = found
end

local function test_taskboard_mechanic(t)
    if not (pda_taskboard and pda_taskboard.get_long_task_description) then
        return t.log("Custom PDA Taskboard absent, skipped")
    end
    local job = task_manager.task_ini:r_string_ex(MECHANIC_TASK, "job_descr")
    if not job then return t.fail(MECHANIC_TASK .. " has no job_descr") end
    local data = { task_id = MECHANIC_TASK }
    pda_taskboard.prepare_task(data)
    local want = strformat(game.translate_string(job), "")
    t.check(data.task_description == want, "a mechanic task shows its job text",
            tostring(data.task_description))
end

local function test_peer_nap(t)
    if ui_sleep_dialog.GUI == nil then ui_sleep_dialog.GUI = ui_sleep_dialog.UISleep() end
    local rolls = 0
    local roll = ui_sleep_dialog.get_immersive_sleep_hours
    if roll then
        ui_sleep_dialog.get_immersive_sleep_hours = function(hours) rolls = rolls + 1; return roll(hours) end
    end
    local from = #log_lines(t)
    ui_sleep_dialog.GUI.forced = 2
    ui_sleep_dialog.dream_callback()
    -- The fade's own callback would save and release the sleep hold.
    level.remove_cam_effector(10)
    ui_sleep_dialog.GUI.forced = nil
    if roll then ui_sleep_dialog.get_immersive_sleep_hours = roll end

    local lines = log_lines(t)
    local failed = matching(lines, from, "dream_callback failed")
    t.check(#failed == 0, "the nap's dream callback runs", table.concat(failed, " | "))
    local asked = matching(lines, from, "blocked peer-local change_game_time")
    t.check(#asked == 0, "the nap asks for no clock change", table.concat(asked, " | "))
    if roll then t.check(rolls == 1, "the sleep mod's own roll ran", "rolls " .. rolls) end
end

return {
    save    = "test_place",
    timeout = 300,

    host = function(t)
        test_nil_use(t)
    end,

    peer = function(t)
        test_world_entry(t)
        test_nil_use(t)
        test_taskboard_mechanic(t)
        test_peer_nap(t)
        test_fast_travel_mdata(t)
    end,
}

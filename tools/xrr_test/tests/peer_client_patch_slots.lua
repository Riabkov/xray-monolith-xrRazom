-- Host + peer: the slots xrr_patch_client stubs out. On the peer each holds its
-- constant (directly, or under a later patch's wrapper), the patch's slot table names
-- exactly this list less its statements, and tasks_defense / tasks_guide no longer
-- receive actor_on_first_update. On the host a sample keeps its own body.

-- Owner path, key, constant: every no-op and constant slot apply() set before the
-- table existed. A `return nil` body is RETURN_NIL.
local SLOTS = {
    { "death_manager", "create_item", "NOP" },
    { "death_manager", "try_spawn_ammo", "NOP" },
    { "death_manager", "try_spawn_powders", "NOP" },
    { "death_manager", "try_spawn_bullets", "NOP" },
    { "death_manager", "try_spawn_casings", "NOP" },
    { "death_manager", "try_spawn_sin_artefacts", "NOP" },
    { "death_manager", "spawn_cosmetics", "NOP" },
    { "death_manager", "set_weapon_drop_condition", "NOP" },
    { "death_manager", "keep_item", "RETURN_FALSE" },
    { "item_money", "actor_on_loot_money", "NOP" },
    { "treasure_manager", "try_spawn_treasure", "NOP" },
    { "treasure_manager", "create_random_stash", "NOP" },
    { "xrs_rnd_npc_loadout", "create_item_on_npc", "NOP" },
    { "xr_box.ph_item_box", "spawn_items", "NOP" },
    { "game_relations", "reset_all_relations", "NOP" },
    { "xr_logic", "spawn_items", "NOP" },
    { "tasks_defense", "actor_on_first_update", "NOP" },
    { "tasks_guide", "actor_on_first_update", "NOP" },
    { "game_setup", "try_spawn_world_item", "NOP" },
    { "ph_door", "try_to_open_door", "NOP" },
    { "ph_door", "try_to_close_door", "NOP" },
    { "task_functor", "smart_control_task_target_functor", "NOP" },
    { "tasks_clear_map", "mutants_in_map", "NOP" },
    { "state_mgr_direction", "turn", "NOP" },
    { "state_mgr_direction", "look_at_object", "NOP" },
    { "xr_effects", "set_weather", "NOP" },
    { "xr_effects", "setup_companion_task", "NOP" },
    { "xr_effects", "spawn_corpse", "NOP" },
    { "utils_obj", "create_squad", "NOP" },
    { "bind_anomaly_field", "dyn_anomalies_refresh", "NOP" },
    { "bind_anomaly_field", "dyn_anomalies_suffle", "NOP" },
    { "bind_anomaly_field", "dyn_anomalies_update", "NOP" },
    { "bind_anomaly_field", "dyn_anomalies_spawn", "NOP" },
    { "bind_anomaly_zone", "force_spawn_artefacts", "NOP" },
    { "dialogs", "drx_sl_give_sl_task", "NOP" },
    { "sim_squad_bounty", "try_spawn", "NOP" },
    { "sim_squad_bounty", "spawn_timer", "RETURN_TRUE" },
    { "sim_squad_bounty", "state_timer", "RETURN_TRUE" },
    { "sim_squad_bounty", "on_game_start", "NOP" },
    { "tasks_chimera_scan", "spawn_on_squad_member", "NOP" },
    { "sim_board.simulation_board", "create_squad", "RETURN_NIL" },
    { "sim_board.simulation_board", "create_squad_at_named_location", "RETURN_NIL" },
    { "sim_board.simulation_board", "assign_squad_to_smart", "RETURN_NIL" },
    { "sim_board.simulation_board", "fill_start_position", "RETURN_NIL" },
    { "smart_terrain.se_smart_terrain", "try_respawn", "NOP" },
    { "smart_terrain.se_smart_terrain", "register_npc", "NOP" },
    { "mob_walker.mob_walker", "update", "NOP" },
    { "mob_walker.mob_walker", "waypoint_callback", "NOP" },
    { "sim_squad_scripted.sim_squad_scripted", "check_online_status", "NOP" },
    { "sim_squad_scripted.sim_squad_scripted", "remove_squad", "NOP" },
    { "sim_squad_scripted.sim_squad_scripted", "sim_available", "NOP" },
    { "sim_squad_scripted.sim_squad_scripted", "add_squad_member", "NOP" },
    { "xr_conditions", "validate_spy_task", "RETURN_FALSE" },
    { "task_status_functor", "spy_task_status_functor", "NOP" },
    { "utils_obj", "switch_online", "NOP" },
    { "bind_anomaly_zone.anomaly_zone_binder", "spawn_artefact_randomly", "NOP" },
    { "dynamic_news_manager.DynamicNewsManager", "TickNews", "RETURN_TRUE" },
    { "dynamic_news_manager.DynamicNewsManager", "TickQuick", "RETURN_TRUE" },
    { "dynamic_news_manager.DynamicNewsManager", "TickSpecial", "RETURN_TRUE" },
    { "dynamic_news_manager.DynamicNewsManager", "TickTask", "RETURN_TRUE" },
    { "dynamic_news_manager.DynamicNewsManager", "TickRandom", "RETURN_TRUE" },
    { "dynamic_news_manager.DynamicNewsManager", "TickCompanion", "RETURN_TRUE" },
    { "dynamic_news_manager.DynamicNewsManager", "npc_on_death_callback", "NOP" },
    { "dynamic_news_manager.DynamicNewsManager", "monster_on_death_callback", "NOP" },
    { "dynamic_news_manager.DynamicNewsManager", "npc_on_get_all_from_corpse", "NOP" },
    { "dynamic_news_manager.DynamicNewsManager", "WelcomeToNetwork", "NOP" },
    { "dynamic_news_manager.DynamicNewsManager", "GossipTaskDRX", "NOP" },
    { "dynamic_news_manager.DynamicNewsManager", "RadioInHeli", "RETURN_FALSE" },
    { "release_body_manager.Crelease_body", "clear", "NOP" },
    { "state_mgr_animation.animation", "set_state", "NOP" },
    { "xr_combat_ignore.action_process_enemy", "enemy_callback", "RETURN_FALSE" },
}

-- Left as statements in apply(), so not rows of its table.
local STATEMENTS = {
    ["tasks_defense.actor_on_first_update"] = true,
    ["tasks_guide.actor_on_first_update"] = true,
    ["task_functor.smart_control_task_target_functor"] = true,
    ["bind_anomaly_field.dyn_anomalies_update"] = true,
    ["dialogs.drx_sl_give_sl_task"] = true,
}

-- Replaced outright by a later patch (no capture of the constant): slot -> its script.
local OVERWRITTEN = {
    ["dialogs.drx_sl_give_sl_task"] = "xrr_patch_quest_drx",
}

local HOST_SAMPLE = {
    { "death_manager", "create_item" },
    { "xr_box.ph_item_box", "spawn_items" },
    { "tasks_defense", "actor_on_first_update" },
    { "bind_anomaly_field", "dyn_anomalies_update" },
    { "sim_board.simulation_board", "create_squad" },
    { "xr_conditions", "validate_spy_task" },
    { "dynamic_news_manager.DynamicNewsManager", "TickNews" },
}

local CONSTANT_NAMES = { "NOP", "RETURN_NIL", "RETURN_TRUE", "RETURN_FALSE" }

local function find_upvalue(fn, name, depth, seen)
    if type(fn) ~= "function" or depth == 0 or seen[fn] then return false end
    seen[fn] = true
    local i = 1
    while true do
        local upvalue_name, value = debug.getupvalue(fn, i)
        if not upvalue_name then return false end
        if upvalue_name == name then return true, value end
        local found, inner = find_upvalue(value, name, depth - 1, seen)
        if found then return true, inner end
        i = i + 1
    end
end

-- The slot is the constant, or a wrapper that captured it a few closures down.
local function holds(fn, constant, depth, seen)
    if fn == constant then return true end
    if type(fn) ~= "function" or depth == 0 or seen[fn] then return false end
    seen[fn] = true
    local i = 1
    while true do
        local upvalue_name, value = debug.getupvalue(fn, i)
        if not upvalue_name then return false end
        if holds(value, constant, depth - 1, seen) then return true end
        i = i + 1
    end
end

local function resolve(path)
    local owner = _G
    for part in path:gmatch("[^.]+") do
        owner = type(owner) == "table" and owner[part] or nil
        if owner == nil then return nil end
    end
    return owner
end

local function describe(fn)
    if type(fn) ~= "function" then return tostring(fn) end
    local info = debug.getinfo(fn, "S")
    return tostring(info.short_src) .. ":" .. tostring(info.linedefined)
end

local function patch_constants(t)
    local constants = {}
    for _, name in ipairs(CONSTANT_NAMES) do
        local found, value = find_upvalue(xrr_patch_client.apply, name, 2, {})
        t.check(found and type(value) == "function", "xrr_patch_client's " .. name .. " reachable", tostring(value))
        constants[name] = value
    end
    return constants
end

local function check_peer_slots(t, constants)
    for _, slot in ipairs(SLOTS) do
        local name = slot[1] .. "." .. slot[2]
        local owner = resolve(slot[1])
        local value = owner and owner[slot[2]]
        if OVERWRITTEN[name] then
            local source = type(value) == "function" and debug.getinfo(value, "S").source or ""
            t.check(source:find(OVERWRITTEN[name], 1, true) ~= nil,
                    name .. " is " .. OVERWRITTEN[name] .. "'s replacement", describe(value))
        else
            t.check(holds(value, constants[slot[3]], 3, {}), name .. " holds " .. slot[3], describe(value))
        end
    end
end

-- Catches a row the table dropped or added, or one given another constant.
local function check_slot_table(t, constants)
    local found, build = find_upvalue(xrr_patch_client.apply, "constant_slots", 1, {})
    if not (found and type(build) == "function") then
        t.check(false, "xrr_patch_client's constant_slots reachable", tostring(build))
        return
    end
    local listed = {}
    local expected_rows = 0
    for _, slot in ipairs(SLOTS) do
        local name = slot[1] .. "." .. slot[2]
        if not STATEMENTS[name] then
            local owner = resolve(slot[1])
            if owner then
                listed[owner] = listed[owner] or {}
                listed[owner][slot[2]] = { name = name, constant = constants[slot[3]], kind = slot[3] }
            end
            expected_rows = expected_rows + 1
        end
    end
    local rows = build()
    local seen = {}
    for _, row in ipairs(rows) do
        local entry = listed[row[1]] and listed[row[1]][row[2]]
        t.check(entry ~= nil, "table row " .. tostring(row[2]) .. " is on the list", tostring(row[1]))
        if entry then
            t.check(not seen[entry.name], "table row " .. entry.name .. " appears once")
            seen[entry.name] = true
            t.check(row[3] == entry.constant, "table row " .. entry.name .. " sets " .. entry.kind, describe(row[3]))
        end
    end
    t.check(#rows == expected_rows, "the table has " .. expected_rows .. " rows", #rows .. " rows")
end

local function first_update_sources()
    local found, intercepts = find_upvalue(axr_main.callback_set, "intercepts", 3, {})
    local sources = {}
    local registered = found and type(intercepts) == "table" and intercepts["actor_on_first_update"]
    if type(registered) ~= "table" then return nil end
    for key in pairs(registered) do
        if type(key) == "function" then sources[#sources + 1] = debug.getinfo(key, "S").source or "" end
    end
    return sources
end

local function check_first_update_unregistered(t)
    local sources = first_update_sources()
    t.check(sources ~= nil, "axr_main's actor_on_first_update set reachable")
    for _, source in ipairs(sources or {}) do
        for _, module in ipairs({ "tasks_defense", "tasks_guide" }) do
            t.check(not source:find(module, 1, true), module .. "'s actor_on_first_update not registered", source)
        end
    end
end

return {
    save    = "29",
    timeout = 60,

    host = function(t)
        local constants = patch_constants(t)
        for _, slot in ipairs(HOST_SAMPLE) do
            local name = slot[1] .. "." .. slot[2]
            local owner = resolve(slot[1])
            local value = owner and owner[slot[2]]
            local stubbed = false
            for _, constant_name in ipairs(CONSTANT_NAMES) do
                if holds(value, constants[constant_name], 3, {}) then stubbed = constant_name end
            end
            t.check(type(value) == "function" and not stubbed, name .. " keeps its own body on the host",
                    describe(value) .. " " .. tostring(stubbed))
        end
    end,

    peer = function(t)
        local constants = patch_constants(t)
        check_peer_slots(t, constants)
        check_slot_table(t, constants)
        check_first_update_unregistered(t)
    end,
}

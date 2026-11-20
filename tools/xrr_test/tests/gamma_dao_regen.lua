-- GAMMA host (-Gamma): after a level change while hosting, the ItemMData prime must
-- not stamp DAO's previous level, so DAO's dispatcher sees a new level and rebuilds
-- its anomalies. Runs once per level; the leg marker rides m_data through the
-- transition save.
local LEG = "xrr_t_dao_from"

-- Loaded at actor_on_first_update, ahead of DAO's dispatcher in actor_on_update.
local seen = { updates = 0 }
local update = drx_da_main and drx_da_main.drx_da_update_dynamic_anomalies
local unregister = drx_da_main and drx_da_main.unregister_drx_da
if level.present() and update and unregister then
    drx_da_main.drx_da_update_dynamic_anomalies = function(...)
        seen.updates = seen.updates + 1
        -- Read here: DAO's save_after_cleanup tempsave may stamp the level legitimately later.
        if seen.updates == 1 then seen.stamp = alife_storage_manager.get_state().drx_da_previous_level end
        return update(...)
    end
    -- Both of the dispatcher's branches end here.
    drx_da_main.unregister_drx_da = function(...)
        if seen.primed_first == nil then seen.primed_first = xrr_item_mdata_ready() end
        return unregister(...)
    end
end

local function change_level(t, smart_name)
    local smart = SIMBOARD.smarts_by_names[smart_name]
    local se = smart and alife_object(smart.id)
    if not se then t.fail("no " .. smart_name .. " smart terrain") end
    alife_storage_manager.get_state()[LEG] = level.name()
    t.log("changing level from " .. level.name() .. " via " .. smart_name)
    ChangeLevel(se.position, se.m_level_vertex_id, se.m_game_vertex_id, vector():set(0, 0, 0))
    t.wait(1e6)   -- this VM dies with the load
end

return {
    save    = "test_place",
    timeout = 300,

    host = function(t)
        if not (update and unregister) then return t.fail("DAO's dispatcher (drx_da_main) is not loaded") end
        if #xrr_item_mdata.manifest == 0 then
            return t.fail("no ItemMData key declared: the prime never fires save_state")
        end
        local state = alife_storage_manager.get_state()
        local from = state[LEG]
        if not from then
            change_level(t, level.name() == "jupiter" and "zat_b40_smart_terrain" or "jup_b1")
        end

        t.check(level.name() ~= from, "host on a new level", from .. " -> " .. level.name())
        t.wait_until(function() return seen.primed_first ~= nil end, 30, "DAO's dispatcher to run")
        t.check(seen.primed_first, "the prime ran before DAO's dispatcher (the order the bug needs)")
        t.check(seen.stamp == from, "the prime left DAO's previous level alone", tostring(seen.stamp))
        t.check(seen.updates > 0, "DAO's dispatcher took the new-level branch", seen.updates .. " update calls")
        state[LEG] = nil
    end,
}

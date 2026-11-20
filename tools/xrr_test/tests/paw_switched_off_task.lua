-- GAMMA host only (-Gamma): a PAW waypoint task that outlives PAW's co-op switch-off
-- keeps its title and description. Without the shim PAW's text functor returns nil,
-- check_task calls set_title(nil), and the null m_Title crashes RPC_UpdateTaskName.
-- The test gives the task with PAW briefly re-enabled, as a solo save would carry it.
local TASK = "task_placeable_waypoint"

local function online_stalker()
    for id, st in pairs(db.storage) do
        local stalker = st.object
        if id ~= 0 and stalker and IsStalker(stalker) and stalker:alive() then return stalker end
    end
end

local function task_info()
    return task_manager.get_task_manager().task_info[TASK]
end

return {
    save    = "test_place",
    timeout = 180,

    host = function(t)
        local twp = tasks_placeable_waypoints
        if not twp then return t.fail("PAW is not installed") end
        t.check(twp.paw_enabled == false, "PAW switched off in the session")

        local target = online_stalker()
        if not target then return t.fail("no online stalker to place the waypoint on") end

        twp.paw_enabled = true
        twp.func_wp_set({ id = target:id() })
        t.wait_until(function()
            local ti = task_info()
            return ti and ti.current_title and ti.current_descr
        end, 30, "the waypoint task's title")
        local title, descr = task_info().current_title, task_info().current_descr
        t.log("given: title=" .. tostring(title) .. " descr=" .. tostring(descr))

        local gt = db.actor:get_task(TASK, true)
        if gt then db.actor:set_active_task(gt) end
        twp.paw_enabled = false

        local ti = task_info()
        local text_functor = task_functor.waypoint_task_text_functor
        t.check(text_functor(TASK, "title", nil, ti) == title, "switched-off functor returns the saved title")
        t.check(text_functor(TASK, "descr", nil, ti) == descr, "switched-off functor returns the saved descr")

        -- Wait for check_task itself to run the switched-off functor, not a clock.
        local calls = 0
        task_functor.waypoint_task_text_functor = function(...)
            calls = calls + 1
            return text_functor(...)
        end
        t.wait_until(function() return calls >= 6 end, 60, "check_task passes over the task")
        task_functor.waypoint_task_text_functor = text_functor
        t.log("check_task title/descr calls: " .. calls)
        ti = task_info()
        t.check(ti and ti.current_title == title, "current_title unchanged", tostring(ti and ti.current_title))
        gt = db.actor:get_task(TASK, true)
        t.check(gt ~= nil, "the engine task still exists")
        -- CGameTask has no description getter; the title covers the set_title path.
        t.check(gt and gt:get_title() ~= nil, "engine title is not null", tostring(gt and gt:get_title()))

        twp.paw_enabled = true
        twp.end_waypoint_task()
        twp.paw_enabled = false
    end,
}

-- Host only: task_manager.task_callback on a state with no reward or penalty to
-- broadcast (here in_progress, as a task give fires it) runs the vanilla chain
-- unprotected. When that chain throws, _G.xrr_completing_task_id must not stay set:
-- later restrictor and fetch pays would be read as part of that task's completion.
local PROBE = "xrr_t_tcb_probe"

return {
    save    = "29",
    timeout = 60,

    host = function(t)
        t.check(_G.xrr_completing_task_id == false, "no task completing before the probe",
                tostring(_G.xrr_completing_task_id))

        -- callbacks_gameobject's wrapper, inside the captured vanilla chain, fires this
        -- unprotected ahead of vanilla task_callback.
        local function throw_for_probe(tsk, state, tm, id)
            if id == PROBE then error("xrr_test: task callback throws", 0) end
        end
        RegisterScriptCallback("actor_on_task_callback", throw_for_probe)
        t.defer(function()
            UnregisterScriptCallback("actor_on_task_callback", throw_for_probe)
            _G.xrr_completing_task_id = false
        end)

        local tsk = { get_id = function() return PROBE end }
        local ok, err = pcall(task_manager.task_callback, tsk, task.in_progress)
        t.check(not ok, "the vanilla chain threw", tostring(err))
        t.check(_G.xrr_completing_task_id == false, "xrr_completing_task_id cleared after the throw",
                tostring(_G.xrr_completing_task_id))
    end,
}

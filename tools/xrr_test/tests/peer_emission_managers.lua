-- Host + peer: the emission managers exist on the peer's first actor update.
-- The runner loads this file from actor_on_first_update, before bind_stalker runs the
-- weather update in that same frame. Clearing last_hour there makes the update call
-- change_period, which indexes surge_manager.SurgeManager: nil there is a FATAL.
local snapshot

if level.present() and db.actor and XrrPeering then
    local surge = surge_manager.SurgeManager
    local psi   = psi_storm_manager and psi_storm_manager.PsiStormManager
    snapshot = {
        surge       = surge ~= nil,
        surge_delta = surge and surge._delta,
        surge_time  = surge and surge.last_surge_time ~= nil,
        psi         = psi ~= nil,
        psi_delta   = psi and psi._delta,
        psi_time    = psi and psi.last_psi_storm_time ~= nil,
    }
    level_weathers.get_weather_manager().last_hour = -1
end

return {
    save    = "29",
    timeout = 360,

    host = function(t)
        t.check(XrrNet():IsListening(), "host session listening")
    end,

    peer = function(t)
        if not snapshot then t.fail("no first-update snapshot taken") end
        t.check(snapshot.surge, "SurgeManager exists at first update")
        t.check(snapshot.surge_delta and snapshot.surge_time, "SurgeManager initialized",
                "delta=" .. tostring(snapshot.surge_delta))
        t.check(snapshot.psi, "PsiStormManager exists at first update")
        t.check(snapshot.psi_delta and snapshot.psi_time, "PsiStormManager initialized",
                "delta=" .. tostring(snapshot.psi_delta))
        -- Reaching here means the forced change_period ran without a FATAL.
        t.check(level_weathers.get_weather_manager().last_hour ~= -1, "change_period ran on first update")
    end,
}

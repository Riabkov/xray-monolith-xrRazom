-- Host only: a join attempted from a loaded solo world starts a join trial, and a trial
-- that never gets an answer leaves the world as it was. No role flag rises while it runs,
-- the player is told it is connecting and then that it failed, the level is unchanged and
-- saves are written locally (the test's save is deleted after). Nothing listens on the
-- address once the host's own session has ended, so the transport's connect timeout ends
-- the trial. Ends the host's session, so it is never in a suite.
-- Drives the direct-IP path; the Steam overlay join shares the trial but is by eye.
local MARKER  = "[xrr_test][host] join_trial_keeps_world: join attempt"
local STARTED = "[xrRazom] join trial (join_host_lan): handshaking from inside the world ("
local FAILED  = "[xrRazom] join trial failed ("
local SAVE    = "xrr_t_join_trial"
local SAVED   = "Game " .. SAVE .. ".scop is successfully saved"

local tips = {}
if level.present() then
    local orig_tip = news_manager.send_tip
    news_manager.send_tip = function(actor, text, ...)
        tips[#tips + 1] = text
        return orig_tip(actor, text, ...)
    end
end

local function tip_count(text)
    local count = 0
    for _, tip in ipairs(tips) do
        if tip == text then count = count + 1 end
    end
    return count
end

-- flush() only asks the logger thread; the wait lets it write before the read.
local function count_after_marker(t, needle)
    flush()
    t.wait(1)
    local file = io.open(getFS():update_path("$logs$", "xray_" .. (os.getenv("USERNAME") or user_name()) .. ".log"), "r")
    if not file then return -1 end
    local seen, count = false, 0
    for line in file:lines() do
        if line:find(MARKER, 1, true) then seen, count = true, 0 end
        if seen and line:find(needle, 1, true) then count = count + 1 end
    end
    file:close()
    return count
end

local function no_role(t, name)
    t.check(not XrrPeering and not XrrSessionActive and not XrrNet():IsConnected(), name,
            string.format("XrrPeering=%s XrrSessionActive=%s connected=%s",
                          tostring(XrrPeering), tostring(XrrSessionActive), tostring(XrrNet():IsConnected())))
end

return {
    save    = "29",
    timeout = 180,

    host = function(t)
        t.defer(function() ui_load_dialog.delete_save_game(SAVE) end)
        t.wait_until(function() return XrrNet():IsListening() end, 30, "the host session")
        XrrNet():EndSession()
        t.check(not XrrHosting and not XrrSessionActive, "the world is solo")

        local level_before = level.name()
        t.log("join_trial_keeps_world: join attempt")
        XrrNet():Connect("127.0.0.1:27015")
        no_role(t, "the trial is no session")
        t.check(tip_count(game.translate_string("st_xrr_join_trial_connecting")) == 1,
                "the player is told the join is connecting", #tips .. " tips")

        t.wait(3)
        no_role(t, "still no session while the trial runs")

        local failed_tip = string.format(game.translate_string("st_xrr_join_trial_failed"),
                                         game.translate_string("ui_xrr_connection_failed"))
        t.wait_until(function() return tip_count(failed_tip) > 0 end, 90, "the trial's failure tip")
        t.check(tip_count(failed_tip) == 1, "the player is told the join failed once", tip_count(failed_tip) .. " tips")
        no_role(t, "no session after the failure")
        t.check(level.present() and level.name() == level_before, "the level is unchanged", level.name())

        local started = count_after_marker(t, STARTED)
        t.check(started == 1, "one trial logged", started .. " lines")
        local failed = count_after_marker(t, FAILED)
        t.check(failed == 1, "one trial failure logged", failed .. " lines")

        t.cmd("save " .. SAVE)
        t.wait(2)
        local saved = count_after_marker(t, SAVED)
        t.check(saved == 1, "the world saves locally", saved .. " lines")
    end,
}

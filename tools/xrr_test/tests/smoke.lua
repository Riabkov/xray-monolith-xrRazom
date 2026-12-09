-- Smoke test: the save loads, the actor lives, the host session listens.
-- The peer checks its join was answered: a connect left waiting would raise the
-- "Connecting..." box, with a Cancel that ends the session, the next time it is at the menu.
local ANSWERED    = "[xrRazom] connect answered: the host's first answer reached the menu"
local NOT_REACHED = "not reached on xrr_menu.INSTANCE"

-- flush() only asks the logger thread; the wait lets it write before the read.
local function count_in_log(t, needle)
    flush()
    t.wait(1)
    local file = io.open(getFS():update_path("$logs$", "xray_" .. os.getenv("USERNAME") .. ".log"), "r")
    if not file then return -1 end
    local count = 0
    for line in file:lines() do
        if line:find(needle, 1, true) then count = count + 1 end
    end
    file:close()
    return count
end

return {
    save    = "29",
    timeout = 360,

    host = function(t)
        t.wait(3)
        t.check(db.actor and db.actor:alive(), "actor alive")
        t.check(level.name() ~= nil, "level loaded", level.name())
        t.check(XrrNet():IsListening(), "host session listening")
        local pos = db.actor:position()
        t.log(string.format("actor at %.1f %.1f %.1f on %s", pos.x, pos.y, pos.z, level.name()))
    end,

    peer = function(t)
        t.check(XrrIsConnected(), "peer connected")
        local answered = count_in_log(t, ANSWERED)
        t.check(answered >= 1, "the host's answer ended the connect wait", "lines=" .. answered)
        local missed = count_in_log(t, NOT_REACHED)
        t.check(missed == 0, "the answer reached the menu", "lines=" .. missed)
    end,
}

-- Host-only smoke test: the save loads, the actor lives, the host session listens.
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
    end,
}

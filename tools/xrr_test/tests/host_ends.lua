-- Host + peer, a launch's last test: the host ends the session with the peer
-- connected, beside a live stalker mirror and a corpse, then plays on solo. The peer
-- must see the reset and tear its world down without a crash.
-- Every message whose trailing fields are read unconditionally must parse cleanly:
-- the join's WORLD_CREATE (gear block), SHOW_START, CLIENT_READY, EMISSION_SYNC_WITH,
-- then GAME_NEWS, an ITEM_INTENT REMOVE and SESSION_RESET. Each side scans its whole
-- log for the reader's "Malformed message", so the check covers the launch.
local IDS  = "xrr_test_ids"    -- host -> peer: "a,b"
local SEEN = "xrr_test_seen"   -- peer -> host: the dropped item's id, once both mirrors are here
local MALFORMED = "[xrRazom][RPC] Malformed message"

local function obj(id) return id and level.object_by_id(id) end

local function peer_nick_and_avatar()
    local p = XrrPlayers()
    for i = 1, p:GetPeerCount() do
        if not p:IsPeerHostAt(i) then
            return p:GetPeerNicknameAt(i), p:GetPeerLocalIdAt(i)
        end
    end
end

local function spawn_ahead(section, dist, angle)
    local a = db.actor
    local dir = vector_rotate_y(a:direction(), angle)
    local lvid = level.vertex_in_direction(a:level_vertex_id(), dir, dist)
    local se = alife():create(section, level.vertex_position(lvid), lvid, a:game_vertex_id())
    return se and se.id
end

-- flush() only asks the logger thread; the wait lets it write before the read.
local function malformed_lines(t)
    flush()
    t.wait(1)
    local f = io.open(getFS():update_path("$logs$", "xray_" .. (os.getenv("USERNAME") or user_name()) .. ".log"), "r")
    if not f then return -1 end
    local n = 0
    for l in f:lines() do
        if l:find(MALFORMED, 1, true) then n = n + 1 end
    end
    f:close()
    return n
end

local SKIP = { bolt = true, device_pda = true, wpn_binoc = true, device_torch = true }

return {
    save    = "test_place",
    timeout = 420,

    host = function(t)
        local p = XrrPlayers()
        local nick, avatar
        t.wait_until(function()
            nick, avatar = peer_nick_and_avatar()
            return nick and nick ~= "" and obj(avatar)
        end, 90, "the peer's avatar")

        db.actor:give_game_news("xrr_test", "host ends news", "ui_inGame2_Radiopomehi", 0, 3000)
        local a = spawn_ahead("sim_default_stalker_0", 7, 0)
        local b = spawn_ahead("flesh_weak", 9, 40)
        if not (a and b) then t.fail("spawn failed") end
        t.wait_until(function() return obj(a) and obj(b) end, 30, "the creatures online")
        -- Late in a long launch a wandering monster may reach it; the check is that it still runs.
        obj(a):invulnerable(true)
        obj(b):kill(db.actor)
        obj(a):force_set_goodwill(5000, db.actor)
        obj(a):force_set_goodwill(5000, obj(avatar))
        p:SetPeerVarOf(nick, IDS, a .. "," .. b)
        t.wait_until(function() return p:GetPeerVarOf(nick, SEEN) ~= "" end, 120, "the peer's drop and both mirrors")
        t.log("peer dropped item " .. p:GetPeerVarOf(nick, SEEN))
        p:SetPeerVarOf(nick, IDS, "")
        p:SetPeerVarOf(nick, SEEN, "")
        t.wait(5)

        local av = obj(avatar)
        local av_pos = av and vector():set(av:position())
        XrrNet():EndSession()
        t.check(not XrrHosting, "host no longer hosting")
        t.check(p:GetPeerCount() == 0, "no peers registered")

        t.wait(10)
        t.check(db.actor:alive() and level.present(), "host plays on solo")
        local sa = alife_object(a)
        t.check(obj(a) ~= nil and obj(a):alive(), "host's own stalker still runs",
                string.format("object=%s alive=%s record=%s online=%s",
                              tostring(obj(a) ~= nil), tostring(obj(a) and obj(a):alive()),
                              tostring(sa ~= nil), tostring(sa and sa.online)))
        local av_now = obj(avatar)
        if av_now and av_pos then
            t.log(string.format("avatar after the end: present, moved %.2f m", av_now:position():distance_to(av_pos)))
        else
            t.log("avatar after the end: gone")
        end
        local bad = malformed_lines(t)
        t.check(bad == 0, "no malformed message on the host", bad .. " lines")
    end,

    peer = function(t)
        XrrNet():ClearPendingError()
        local p = XrrPlayers()
        local count, victim = 0, nil
        db.actor:iterate_inventory(function(_, item)
            count = count + 1
            local sec = item:section()
            if not victim and not SKIP[sec] and not IsWeapon(item) and not IsOutfit(item)
               and not IsHeadgear(item) then
                victim = item
            end
        end, db.actor)
        t.check(count > 0, "peer joined with gear", tostring(count) .. " items")
        t.check(db.actor:money() > 0, "peer joined with money", tostring(db.actor:money()))

        local ids = {}
        t.wait_until(function()
            ids = {}
            for n in p:GetPeerVar(IDS):gmatch("%d+") do ids[#ids + 1] = tonumber(n) end
            return #ids == 2
        end, 90, "the host's creature ids")
        t.wait_until(function() return obj(ids[1]) and obj(ids[2]) end, 60, "both mirrors here")
        t.wait_until(function() return obj(ids[1]):alive() and not obj(ids[2]):alive() end, 20, "a live mirror and a corpse")
        t.check(true, "a live mirror and a corpse beside the peer")

        if not victim then t.fail("no droppable item") end
        local id, sec = victim:id(), victim:section()
        db.actor:drop_item(victim)
        t.wait_until(function()
            local o = level.object_by_id(id)
            return not o or o:parent() == nil
        end, 20, "the item out of the inventory")
        t.log("dropped " .. sec .. " id=" .. id)
        -- Before the reset: the level unloads a frame or two after it, so no read then.
        local bad = malformed_lines(t)
        t.check(bad == 0, "no malformed message on the peer", bad .. " lines")
        p:SetPeerVar(SEEN, tostring(id))

        -- Every tick, never inside t.wait: the level unloads a frame or two after the reset.
        t.wait_until(function() return XrrNet():PendingError() ~= "" end, 90, "the host to end the session")
        t.check(true, "session reset seen: " .. XrrNet():PendingError())
    end,
}

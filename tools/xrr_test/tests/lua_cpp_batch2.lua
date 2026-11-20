-- Host + peer: the paths batch 2 moved from Lua into C++, each driven end to end.
--   medkit  Lua on_rescue_granted spends the section it is given, and nothing for one not carried
--           (C++ medkit_to_consume runs only on a real RESCUE_RESULT: not covered here)
--   sound   a peer's PEER_ANIM sound plays on the host through the COnBeforePlayScriptSound hook
--   box     a peer's Lua box:use(db.actor) asks the host for the contents (kind 0)
--   corpse  a peer's use of a dead stalker mirror asks for the corpse contents (kind 1)
--   talk    a peer's talk window, once open under its NPC lock, sends the quest list request
-- The peer's own session end is peer_leaves.lua.
local GO  = "xrr_t_lc2_go"    -- host -> peer: "<phase>|<payload>"
local ACK = "xrr_t_lc2_ack"   -- peer -> host: "<phase>|ok" or "<phase>|<what failed>"
local SOUND = "xrr_rescue\\xrr_rescue"

local function obj(id) return id and level.object_by_id(id) end

local function guest()
    local players = XrrPlayers()
    for i = 1, players:GetPeerCount() do
        if not players:IsPeerHostAt(i) then return players:GetPeerNicknameAt(i), players:GetPeerLocalIdAt(i) end
    end
end

-- Remaining uses: a medkit is multi-use, and a grant spends one use.
local function uses(sec)
    local count = 0
    db.actor:iterate_inventory(function(_, item)
        if item:section() == sec then count = count + item:get_remaining_uses() end
    end, db.actor)
    return count
end

local function spawn_ahead(section, dist, angle)
    local actor = db.actor
    local lvid = level.vertex_in_direction(actor:level_vertex_id(), vector_rotate_y(actor:direction(), angle), dist)
    local se = alife():create(section, level.vertex_position(lvid), lvid, actor:game_vertex_id())
    return se and se.id
end

local function log_path()
    return getFS():update_path("$logs$", "xray_" .. (os.getenv("USERNAME") or user_name()) .. ".log")
end

local function log_size()
    local file = io.open(log_path(), "r")
    if not file then return 0 end
    local count = 0
    for _ in file:lines() do count = count + 1 end
    file:close()
    return count
end

-- flush() only asks the logger thread; the wait lets it write before the read. Only lines
-- after `from` count, so an earlier test's line never matches. The needle must end the
-- line, so "npc=12" never matches "npc=123".
local function log_has(t, needle, from)
    flush()
    t.wait(1)
    local file = io.open(log_path(), "r")
    if not file then return false end
    local found, line_number = false, 0
    for line in file:lines() do
        line_number = line_number + 1
        if line_number > from and line:gsub("%s+$", ""):sub(-#needle) == needle then found = true break end
    end
    file:close()
    return found
end

return {
    save    = "29",
    timeout = 360,

    host = function(t)
        local players = XrrPlayers()
        local nick, avatar
        t.wait_until(function()
            nick, avatar = guest()
            return nick and nick ~= "" and obj(avatar)
        end, 90, "the peer's avatar")
        local function say(phase, payload) players:SetPeerVarOf(nick, GO, phase .. "|" .. (payload or "")) end
        local function acked(phase)
            local answer
            t.wait_until(function()
                answer = players:GetPeerVarOf(nick, ACK)
                return answer:find("^" .. phase .. "|") ~= nil
            end, 60, "the peer's " .. phase)
            t.check(answer:sub(#phase + 2) == "ok", "peer: " .. phase, answer:sub(#phase + 2))
        end

        local carried = uses("medkit")
        alife_create_item("medkit", db.actor)
        t.wait_until(function() return uses("medkit") > carried end, 10, "the medkit in the inventory")
        t.wait(1)
        local before = uses("medkit")
        xrr_wounded.on_rescue_granted("medkit")
        t.wait_until(function() return uses("medkit") < before end, 10, "the medkit use spent")
        t.check(uses("medkit") == before - 1, "on_rescue_granted spent one medkit use")
        before = uses("medkit")
        xrr_wounded.on_rescue_granted("medkit_absent")
        t.wait(1)
        t.check(uses("medkit") == before, "an uncarried section spends nothing")

        local orig_hook = _G.COnBeforePlayScriptSound
        local heard
        _G.COnBeforePlayScriptSound = function(file, pos, source)
            if file == SOUND then
                heard = source and source:id() or -1
                return { volume_mult = 0 }
            end
            if orig_hook then return orig_hook(file, pos, source) end
        end
        say("sound", "")
        acked("sound")
        t.wait_until(function() return heard ~= nil end, 15, "the peer's anim sound")
        _G.COnBeforePlayScriptSound = orig_hook
        t.check(heard == avatar, "anim sound played anchored to the avatar", tostring(heard) .. " vs " .. tostring(avatar))

        local se = alife_create("inv_backpack", db.actor:position(),
                                db.actor:level_vertex_id(), db.actor:game_vertex_id())
        if not se then return t.fail("inv_backpack create returned nil") end
        local box = se.id
        t.wait_until(function() return obj(box) ~= nil end, 15, "the box online")
        say("box", tostring(box))
        acked("box")
        alife_release_id(box)

        local corpse = spawn_ahead("sim_default_stalker_0", 6, -40)
        local talker = spawn_ahead("sim_default_stalker_0", 4, 40)
        if not (corpse and talker) then return t.fail("stalker spawn failed") end
        t.wait_until(function() return obj(corpse) and obj(talker) end, 30, "the stalkers online")
        obj(corpse):kill(db.actor)
        t.wait_until(function() return not obj(corpse):alive() end, 10, "the corpse")
        say("corpse", tostring(corpse))
        acked("corpse")

        obj(talker):force_set_goodwill(5000, db.actor)
        obj(talker):force_set_goodwill(5000, obj(avatar))
        -- A fresh stalker is talkable only once its logic has set up; under load that
        -- takes longer than the corpse phase, and the host refuses the peer's talk lock.
        t.wait_until(function() return obj(talker):is_talk_enabled() end, 30, "the talker talkable")
        local orig_req = _G.OnQuestListRequest
        local asked
        _G.OnQuestListRequest = function(conn, npc)
            asked = npc
            return orig_req(conn, npc)
        end
        say("talk", tostring(talker))
        acked("talk")
        t.wait_until(function() return asked ~= nil end, 15, "the peer's quest list request")
        _G.OnQuestListRequest = orig_req
        t.check(asked == talker, "quest list request names the talked-to NPC", tostring(asked))

        t.peers_done()
        players:SetPeerVarOf(nick, GO, "")
        players:SetPeerVarOf(nick, ACK, "")
        for _, id in ipairs({ corpse, talker }) do
            if alife_object(id) then alife_release_id(id) end
        end
    end,

    peer = function(t)
        local players = XrrPlayers()
        local from = log_size()
        local function wait_go(phase)
            local payload
            t.wait_until(function()
                payload = players:GetPeerVar(GO):match("^" .. phase .. "|(.*)$")
                return payload ~= nil
            end, 120, "the host's " .. phase)
            return payload
        end
        local function ack(phase, ok, detail)
            t.check(ok, phase, detail)
            players:SetPeerVar(ACK, phase .. "|" .. (ok and "ok" or tostring(detail)))
        end

        wait_go("sound")
        t.check(_G.OnPlaySound == nil, "the Lua OnPlaySound export is gone")
        XrrPlayers():SendPeerAnim("sleep_idle_0", 1.6, SOUND)
        ack("sound", true)

        local box = tonumber(wait_go("box"))
        t.wait_until(function() return obj(box) ~= nil end, 30, "the box here")
        t.main(function() obj(box):use(db.actor) end)
        local ok = log_has(t, "object use -> container request id=" .. box .. " kind=0", from)
        t.main(hide_hud_inventory)
        ack("box", ok, "no contents request for box " .. box)

        local corpse = tonumber(wait_go("corpse"))
        t.wait_until(function() return obj(corpse) ~= nil and not obj(corpse):alive() end, 30, "the corpse here")
        t.main(function() obj(corpse):use(db.actor) end)
        ok = log_has(t, "object use -> container request id=" .. corpse .. " kind=1", from)
        t.main(hide_hud_inventory)
        ack("corpse", ok, "no contents request for corpse " .. corpse)

        local talker = tonumber(wait_go("talk"))
        t.wait_until(function() return obj(talker) ~= nil and obj(talker):alive() end, 30, "the talker here")
        t.main(function() db.actor:run_talk_dialog(obj(talker), false) end)
        local line = "talk dialog opened -> quest list request npc=" .. talker
        local deadline = time_global() + 15000
        ok = false
        while not ok and time_global() < deadline do ok = log_has(t, line, from) end
        t.main(function() if db.actor:is_talking() then db.actor:stop_talk() end end)
        ack("talk", ok, "no quest list request line for npc " .. talker)
    end,
}

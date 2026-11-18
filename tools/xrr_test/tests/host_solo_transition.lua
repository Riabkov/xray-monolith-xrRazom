-- Host + peer: walks the "host transition with no peers" reset path. After a round on
-- Zaton the peer leaves, the host changes level alone and the peer joins on Jupiter;
-- after a round there it leaves again, the host loads a save alone and it joins that.
-- A round: a host stalker's mirror dies with the host's kill, and a host gift reaches
-- the peer and lands on the host's ground when the peer drops it.
-- Each role tells its entries apart by its own marker lines: the log is per launch.
local STAGE = "xrr_t_solo_stage"   -- host -> peer: "leave"
local IDS   = "xrr_t_solo_ids"     -- host -> peer: the stalker
local GIFT  = "xrr_t_solo_gift"    -- host -> peer: the gift's id
local DONE  = "xrr_t_solo_done"    -- peer -> host: "<round>:ok" or "<round>:fail"
local SAVE  = "xrr_test_solo"

local SOLO_LEVEL = "[xrr_test][host] host_solo_transition: solo level change"
local SOLO_LOAD  = "[xrr_test][host] host_solo_transition: solo save load"
local LEFT       = "[xrr_test][peer] host_solo_transition: leaving"

local MALFORMED = "[xrRazom][RPC] Malformed message"
local SESSION_IDLE = "-> Idle (session end)"
local LIVE         = "-> Live (world ready)"
local LEVEL_END    = "[xrRazom] lifetime end: level ("
local SYNC_RESET   = "[xrRazom][player-sync] reset"
local ARRIVED      = "[xrRazom] set_game_loaded(true)"
local SOLO_LOADED  = "on_host_save_load: no peers"

local function obj(id) return id and level.object_by_id(id) end

-- Hooked when the file loads, ahead of the join's CLIENT_READY in every entry.
local tips = {}
if level.present() and news_manager then
    local orig_tip = news_manager.send_tip
    news_manager.send_tip = function(actor, text, ...)
        tips[#tips + 1] = text
        return orig_tip(actor, text, ...)
    end
end

local function joined_tips(nick)
    local joined, count = string.format(game.translate_string("ui_xrr_join_joined"), nick), 0
    for _, text in ipairs(tips) do
        if text == joined then count = count + 1 end
    end
    return count
end

-- flush() only asks the logger thread; the wait lets it write before the read. The
-- file is named for the Windows user at startup; user_name() can change later.
local function log_lines(t)
    flush()
    t.wait(1)
    local file = io.open(getFS():update_path("$logs$", "xray_" .. (os.getenv("USERNAME") or user_name()) .. ".log"), "r")
    if not file then return {} end
    local out = {}
    for line in file:lines() do out[#out + 1] = line end
    file:close()
    return out
end

local function last_index(lines, needle)
    for i = #lines, 1, -1 do
        if lines[i]:find(needle, 1, true) then return i end
    end
end

local function first_index_after(lines, from, needle)
    for i = (from or 0) + 1, #lines do
        if lines[i]:find(needle, 1, true) then return i end
    end
end

-- Lines strictly between from and upto; no upto counts to the end.
local function count_between(lines, from, upto, needle)
    local count = 0
    for i = (from or 0) + 1, (upto or #lines + 1) - 1 do
        if lines[i]:find(needle, 1, true) then count = count + 1 end
    end
    return count
end

local function count_after(lines, from, needle, also)
    local count = 0
    for i = (from or 0) + 1, #lines do
        if lines[i]:find(needle, 1, true) and (not also or lines[i]:find(also, 1, true)) then count = count + 1 end
    end
    return count
end

-- Logged, not asserted: some are routine; the counts are the before/after data.
local function log_stale_id_counts(t, lines, from)
    t.log(string.format("stale-id lines since the transition: possess=%d rows=%d worldseed_dropping=%d",
                        count_after(lines, from, "![xrRazom][possess]"),
                        count_after(lines, from, "![xrRazom][rows]"),
                        count_after(lines, from, "[xrRazom][worldseed] dropping")))
end

local function eventually(t, pred, sec)
    for _ = 1, sec * 2 do
        if pred() then return true end
        t.wait(0.5)
    end
    return pred()
end

-- The roster calls are 1-based.
local function peer_slot()
    local players = XrrPlayers()
    for i = 1, players:GetPeerCount() do
        if not players:IsPeerHostAt(i) then
            return players:GetPeerNicknameAt(i), players:GetPeerNetidAt(i), players:GetPeerLocalIdAt(i)
        end
    end
end

local function parent_of(id)
    local se = id and alife_object(id)
    return se and se.parent_id
end

local function held_by_actor(id)
    local object = level.object_by_id(id)
    local parent = object and object:parent()
    return parent ~= nil and parent:id() == db.actor:id()
end

-- No wait between the leave and the caller's transition: a quick rejoin would turn
-- it into one with a peer.
local function send_away(t, players, nick)
    players:SetPeerVarOf(nick, STAGE, "leave")
    t.wait_until(function() return players:GetPeerCount() == 0 end, 90, "the peer to leave")
    players:SetPeerVarOf(nick, STAGE, "")
    t.check(XrrIsHosted(), "still hosting with no peer")
end

local function host_join_checks(t, players, nick, from, round)
    local lines = log_lines(t)
    local hello = count_after(lines, from, "HELLO accepted: peer_id=", " nick=" .. nick .. " ")
    -- At least one: an attempt held over the host's load screen may be closed and retried.
    t.check(hello >= 1, round .. ": a HELLO accepted for the peer", hello .. " lines")
    t.check(count_after(lines, from, "HELLO from already-known peer") == 0, round .. ": no HELLO taken for a known peer")
    t.check(eventually(t, function() return XrrPeerCount == players:GetPeerCount() end, 5),
            round .. ": XrrPeerCount matches the roster", tostring(XrrPeerCount) .. " vs " .. players:GetPeerCount())
    t.check(eventually(t, function() return joined_tips(nick) >= 1 end, 20), round .. ": a joined tip")
    t.wait(2)
    t.check(joined_tips(nick) == 1, round .. ": exactly one joined tip", joined_tips(nick) .. " shown")
    local bad = count_after(lines, from, MALFORMED)
    t.check(bad == 0, round .. ": no malformed message on the host", bad .. " lines")
    log_stale_id_counts(t, lines, from)
end

local function host_world_round(t, players, nick, round)
    local _, netid, avatar = peer_slot()
    t.wait_until(function() local object = obj(avatar) return object and object:position():distance_to(db.actor:position()) < 60 end,
                 60, "the peer's avatar near the host")
    local actor = db.actor
    local lvid = level.vertex_in_direction(actor:level_vertex_id(), actor:direction(), 6)
    local se = alife():create("sim_default_stalker_0", level.vertex_position(lvid), lvid, actor:game_vertex_id())
    t.wait_until(function() return se and obj(se.id) end, 30, "the stalker online")
    players:SetPeerVarOf(nick, IDS, tostring(se.id))
    t.wait(6)
    obj(se.id):kill(db.actor)

    local gift = alife_create_item("bandage", db.actor)
    if not gift then t.fail("bandage not created") end
    t.wait_until(function() return held_by_actor(gift.id) end, 10, "the bandage in the host's inventory")
    players:SendGiveItem(netid, gift.id)
    t.wait_until(function() return parent_of(gift.id) == avatar end, 15, "the gift in the avatar")
    players:SetPeerVarOf(nick, GIFT, tostring(gift.id))
    t.wait_until(function() return parent_of(gift.id) == 65535 end, 60, "the peer's drop on the host's ground")
    t.check(true, round .. ": the gift went to the peer and its drop came back")

    t.wait_until(function() return players:GetPeerVarOf(nick, DONE):find("^" .. round .. ":") ~= nil end, 180,
                 "the peer's " .. round .. " verdict")
    t.check(players:GetPeerVarOf(nick, DONE) == round .. ":ok", "peer: " .. round .. " round", players:GetPeerVarOf(nick, DONE))
    for _, key in ipairs({ IDS, GIFT, DONE }) do players:SetPeerVarOf(nick, key, "") end
end

-- The join window starts at this peer's last session end.
local function peer_join_checks(t, round)
    local ok = t.check(XrrNet():IsConnected() and XrrSessionActive == true and XrrHosting == false,
                       round .. ": a client session")
    local lines = log_lines(t)
    local from = last_index(lines, SESSION_IDLE)
    ok = t.check(count_after(lines, from, LIVE) >= 1, round .. ": the join reached Live") and ok
    local bad = count_after(lines, from, MALFORMED)
    ok = t.check(bad == 0, round .. ": no malformed message on the peer", bad .. " lines") and ok
    log_stale_id_counts(t, lines, from)
    return ok
end

local function peer_world_round(t, round, ok)
    local players = XrrPlayers()
    local id
    t.wait_until(function() id = tonumber(players:GetPeerVar(IDS)); return id ~= nil end, 120, "the host's stalker")
    t.wait_until(function() return obj(id) ~= nil end, 60, "the stalker mirror")
    t.wait_until(function() local object = obj(id) return object and not object:alive() end, 30, "the host's kill")
    t.check(true, round .. ": the mirror died with the host's kill")

    local gift
    t.wait_until(function() gift = tonumber(players:GetPeerVar(GIFT)); return gift ~= nil end, 60, "the host's gift")
    t.wait_until(function() return held_by_actor(gift) end, 20, "the gift in our inventory")
    ok = t.check(level.object_by_id(gift):section() == "bandage", round .. ": the gift arrived as sent") and ok
    db.actor:drop_item(level.object_by_id(gift))
    t.wait_until(function() return not held_by_actor(gift) end, 10, "the gift dropped")
    players:SetPeerVar(DONE, round .. ":" .. (ok and "ok" or "fail"))
end

local function leave(t)
    t.log("host_solo_transition: leaving")
    _G.XrrPeerWorldOrphaned = true
    XrrNet():EndSession()
    t.cmd("disconnect")
    t.wait(1e6)   -- this VM dies; the runner reconnects from the menu
end

return {
    save         = "test_place",
    timeout      = 600,
    join_timeout = 400,
    reloads      = true,

    host = function(t)
        local players = XrrPlayers()
        local nick
        t.wait_until(function()
            local found_nick, _, avatar = peer_slot()
            nick = found_nick
            return nick and nick ~= "" and obj(avatar)
        end, 120, "the peer's avatar")
        local lines = log_lines(t)
        local level_at, load_at = last_index(lines, SOLO_LEVEL), last_index(lines, SOLO_LOAD)
        t.defer(function()
            for _, key in ipairs({ STAGE, IDS, GIFT, DONE }) do players:SetPeerVarOf(nick, key, "") end
        end)

        if not level_at then
            if level.name() == "jupiter" then t.fail("the fixture save must not be on Jupiter") end
            local smart = SIMBOARD.smarts_by_names["jup_b1"]
            local se = smart and alife_object(smart.id)
            if not se then t.fail("no jup_b1 smart terrain") end
            host_world_round(t, players, nick, "zaton")
            send_away(t, players, nick)
            t.log("host_solo_transition: solo level change")
            ChangeLevel(se.position, se.m_level_vertex_id, se.m_game_vertex_id, vector():set(0, 0, 0))
            t.wait(1e6)   -- this VM dies with the load
        end

        if not load_at then
            t.check(level.name() == "jupiter", "host on Jupiter", level.name())
            local with_peers = count_after(lines, level_at, "[xrRazom] Host level change -> ")
            t.check(with_peers == 0, "the level change ran with no peer", with_peers .. " with-peer lines")
            local arrived = first_index_after(lines, level_at, ARRIVED)
            local level_ends = count_between(lines, level_at, arrived, LEVEL_END)
            t.check(level_ends >= 1, "the solo level change ended the host's level", level_ends .. " lines")
            local level_resets = count_between(lines, level_at, arrived, SYNC_RESET)
            t.check(level_resets >= 1, "the solo level change reset player sync", level_resets .. " lines")
            host_join_checks(t, players, nick, level_at, "level")
            host_world_round(t, players, nick, "level")
            -- Saved with the peer in, so the loaded record is this session's.
            t.cmd("save " .. SAVE)
            send_away(t, players, nick)
            t.log("host_solo_transition: solo save load")
            for _ = 1, 3 do
                t.cmd("load " .. SAVE)
                t.wait(5)   -- this VM dies with the load
            end
            t.fail("the load of " .. SAVE .. " never started")
        end

        local solo = count_after(lines, load_at, SOLO_LOADED)
        t.check(solo == 1, "the save load ran with no peer", solo .. " no-peer lines")
        -- The reset runs ahead of the no-peer line, which closes the branch.
        local load_resets = count_between(lines, load_at, first_index_after(lines, load_at, SOLO_LOADED), SYNC_RESET)
        t.check(load_resets >= 1, "the solo save load reset player sync", load_resets .. " lines")
        host_join_checks(t, players, nick, load_at, "load")
        host_world_round(t, players, nick, "load")
    end,

    peer = function(t)
        local players = XrrPlayers()
        local left = count_after(log_lines(t), 0, LEFT)
        if left == 0 then
            peer_world_round(t, "zaton", true)
            t.wait_until(function() return players:GetPeerVar(STAGE) == "leave" end, 120, "the host's go to leave")
            leave(t)
        end
        local round = left == 1 and "level" or "load"
        peer_world_round(t, round, peer_join_checks(t, round))
        if left == 1 then
            t.wait_until(function() return players:GetPeerVar(STAGE) == "leave" end, 240, "the host's second go to leave")
            leave(t)
        end
        t.wait(3)
    end,
}

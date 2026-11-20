-- Host + peer, GAMMA: New Storylines' story scanner (operacia_monolith.actor_on_update).
-- Run with -Peer -Gamma.
--   informer  in its 21:00-23:00 window the host gives cs_story_task1 and spawns the
--             informer; the peer, whose copy crashed on that spawn, stays up
--             and receives the task
--   pda       a cs_informer_pda the peer carries starts cs_story_task2 on the host
local PDA = "cs_informer_pda"
local WINDOW_START_MIN = 21 * 60 + 30
local GO = "xrr_ns_go"   -- host -> peer: the save's later story state is cleared
local SURVIVED = "xrr_ns_survived"   -- peer -> host: a scanner period in the crash state

local function peer_nick()
    local players = XrrPlayers()
    for i = 1, players:GetPeerCount() do
        if not players:IsPeerHostAt(i) then return players:GetPeerNicknameAt(i) end
    end
end

local function in_window()
    local hours = level.get_time_hours()
    return hours >= 21 and hours < 23
end

local function has_task(id)
    return task_manager.get_task_manager().task_info[id] ~= nil
end

local function informers()
    local alive, dead = 0, 0
    for id = 1, 65534 do
        local se = alife_object(id)
        if se and se:section_name() == "cs_informer" then
            if se:alive() then alive = alive + 1 else dead = dead + 1 end
        end
    end
    return alive, dead
end

return {
    save    = "test_place",
    timeout = 300,

    host = function(t)
        if not operacia_monolith then t.fail("New Storylines is not installed") end
        local nick
        t.wait_until(function() nick = peer_nick(); return nick and nick ~= "" end, 90, "the peer's nickname")
        for _, id in ipairs({ "cs_story_task1", "cs_story_task2" }) do
            if has_task(id) then t.fail("the save already has task " .. id) end
        end
        -- The save may be past this step; the disables reach the peer too.
        for _, info in ipairs({ "cs_task1_start", "cs_task2_start", "cs1_fail" }) do
            if has_alife_info(info) then
                t.log("clearing " .. info)
                db.actor:disable_info_portion(info)
            end
        end
        local alive0, dead0 = informers()

        local now = level.get_time_hours() * 60 + level.get_time_minutes()
        local delay = (WINDOW_START_MIN - now) % 1440
        level.change_game_time(0, math.floor(delay / 60), delay % 60)
        t.check(in_window(), "host clock in the informer window", tostring(level.get_time_hours()))

        -- The host's scanner waits until the peer has sat in the crash state.
        local scanner = operacia_monolith.actor_on_update
        UnregisterScriptCallback("actor_on_update", scanner)
        if not has_alife_info("cs_story_task0_done") then db.actor:give_info_portion("cs_story_task0_done") end
        local players = XrrPlayers()
        players:SetPeerVarOf(nick, SURVIVED, "")
        players:SetPeerVarOf(nick, GO, "1")
        t.wait_until(function() return players:GetPeerVarOf(nick, SURVIVED) == "1" end, 150, "the peer's crash-state period")
        t.check(not has_alife_info("cs_task1_start"), "nobody took the informer branch meanwhile")
        RegisterScriptCallback("actor_on_update", scanner)

        t.wait_until(function() return has_alife_info("cs_task1_start") end, 30, "the scanner's informer branch")
        t.check(has_task("cs_story_task1"), "host gave cs_story_task1")
        local alive, dead = informers()
        t.check(alive + dead == alive0 + dead0 + 1, "one informer spawned",
            string.format("alive=%d dead=%d, before alive=%d dead=%d", alive, dead, alive0, dead0))

        t.check(db.actor:object(PDA) == nil, "host holds no informer PDA")
        t.check(not has_alife_info("cs_task2_start"), "no PDA branch before the peer has it")
        t.wait_until(function() return has_alife_info("cs_task2_start") end, 90, "the PDA branch for the peer's PDA")
        t.check(db.actor:object(PDA) == nil, "host still holds no PDA")
        t.check(has_task("cs_story_task2"), "host gave cs_story_task2")
    end,

    peer = function(t)
        local players = XrrPlayers()
        t.wait_until(function()
            return players:GetPeerVar(GO) == "1" and has_alife_info("cs_story_task0_done")
               and not has_alife_info("cs_task1_start") and in_window()
        end, 120, "the crash state: info, no cs_task1_start, clock in the window")
        -- One full scanner period in that state: the unmuted peer copy crashed here.
        t.wait(15)
        t.check(not has_alife_info("cs_task1_start"), "peer survived a scanner period in the crash state")
        players:SetPeerVar(SURVIVED, "1")
        t.wait_until(function() return has_alife_info("cs_task1_start") and has_task("cs_story_task1") end,
            60, "cs_story_task1 from the host")

        local id = alife_create_item(PDA, db.actor)
        t.check(id and id ~= -1, "PDA created through the host", tostring(id))
        t.wait_until(function() return db.actor:object(PDA) ~= nil end, 30, "the PDA in the peer's inventory")
        t.wait_until(function() return has_alife_info("cs_task2_start") and has_task("cs_story_task2") end,
            90, "cs_story_task2 from the host")
        t.check(true, "peer received cs_story_task2")
    end,
}

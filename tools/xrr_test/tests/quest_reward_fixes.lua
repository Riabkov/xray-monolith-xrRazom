-- Host + peer: a condlist give_item reaches peers only when it targets the host's
-- actor; frar's pay relays under its own task and a host dialog pay in the same
-- second does not; a peer's debug_mode_flag_on stays on the peer. give_letter's
-- relay is judged from the peer log (`OnQuestReward … @give_letter`): whether a
-- note item results depends on the peer's own unlocked notes.
local PHASE = "xrr_test_phase"    -- host -> peer
local ACK   = "xrr_test_ack"      -- peer -> host: the phase it finished
local PROBE = "xrr_test_info_probe"
local ITEM  = "beer"
local FETCH_VAR = "xrr_test_fetch"

local function count_item(sec)
    local count = 0
    db.actor:iterate_inventory(function(_, item) if item:section() == sec then count = count + 1 end end)
    return count
end

local function peer_nick()
    local players = XrrPlayers()
    for i = 1, players:GetPeerCount() do
        if not players:IsPeerHostAt(i) then return players:GetPeerNicknameAt(i) end
    end
end

local function online_stalker()
    for id, st in pairs(db.storage) do
        local stalker = st.object
        if id ~= 0 and stalker and IsStalker(stalker) and stalker:alive() then return stalker end
    end
end

-- Runs effects the way a condlist does, so the reward wrappers capture.
local function fire(npc, effects)
    local cl = xr_logic.parse_condlist(npc, "xrr_test", "on_info", effects)
    xr_logic.pick_section_from_condlist(db.actor, npc, cl)
end

return {
    save    = "29",
    timeout = 300,

    host = function(t)
        local players = XrrPlayers()
        local nick
        t.wait_until(function() nick = peer_nick(); return nick and nick ~= "" end, 90, "the peer")

        t.check(rawget(_G, "xrr_in_reward_effect") == false, "xrr_in_reward_effect seeded false",
                tostring(rawget(_G, "xrr_in_reward_effect")))

        local function phase(name)
            players:SetPeerVarOf(nick, PHASE, name)
            t.wait_until(function() return players:GetPeerVarOf(nick, ACK) == name end, 60, "peer ack " .. name)
        end
        phase("baseline")

        local npc = online_stalker()
        if npc then
            t.log("give_item to npc " .. npc:id() .. " " .. npc:section())
            fire(npc, "%=give_item(" .. ITEM .. ")%")
        else
            t.check(false, "an online stalker for the NPC give_item", "none online")
        end
        t.wait(5)
        phase("npc_given")

        fire(db.actor, "%=give_item(" .. ITEM .. ") =give_letter(recipe_cooking_1)%")
        phase("actor_given")

        -- frar on a planted fetch item, then a host dialog pay right behind it.
        save_var(db.actor, FETCH_VAR, "vodka")
        alife_create_item("vodka", db.actor)
        t.wait_until(function() return db.actor:object("vodka") ~= nil end, 10, "the planted vodka")
        -- Which time events frar asks for: its pay rides the "delay_reward" one, and
        -- CreateTimeEvent silently keeps an event already queued under that name.
        local asked = {}
        local real_create = _G.CreateTimeEvent
        _G.CreateTimeEvent = function(ev_id, act_id, ...)
            asked[#asked + 1] = tostring(ev_id) .. "/" .. tostring(act_id)
            return real_create(ev_id, act_id, ...)
        end
        _G.xrr_completing_task_id = "xrr_test_frar"
        local ok, err = pcall(xr_effects.fetch_reward_and_remove, db.actor, db.actor, { FETCH_VAR, "1" })
        _G.xrr_completing_task_id = false
        _G.CreateTimeEvent = real_create
        t.log("frar asked for time events: " .. (asked[1] and table.concat(asked, ", ") or "none"))
        t.check(ok, "frar ran", tostring(err))
        dialogs_agr_u.give_money_reward(db.actor, db.actor)
        t.log("frar armed, dialog pay fired")
        t.wait(4)
        save_var(db.actor, FETCH_VAR, nil)
        phase("frar_paid")

        if has_alife_info("debug_mode_flag_on") then db.actor:disable_info_portion("debug_mode_flag_on") end
        phase("give_info")
        t.wait_until(function() return has_alife_info(PROBE) end, 30, "the peer's probe info")
        t.wait(3)
        t.check(not has_alife_info("debug_mode_flag_on"), "peer's debug_mode_flag_on not on the host")
        db.actor:disable_info_portion(PROBE)

        phase("end")
        players:SetPeerVarOf(nick, PHASE, "")
        players:SetPeerVarOf(nick, ACK, "")
    end,

    peer = function(t)
        local players = XrrPlayers()
        local base_items, base_money
        local function wait_phase(name)
            t.wait_until(function() return players:GetPeerVar(PHASE) == name end, 120, "phase " .. name)
        end
        local function ack(name) players:SetPeerVar(ACK, name) end

        wait_phase("baseline")
        base_items = count_item(ITEM)
        ack("baseline")

        wait_phase("npc_given")
        t.wait(2)
        t.check(count_item(ITEM) == base_items, "NPC-targeted give_item not relayed",
                string.format("before=%d now=%d", base_items, count_item(ITEM)))
        ack("npc_given")

        t.wait_until(function() return count_item(ITEM) == base_items + 1 end, 15, "the actor give_item")
        ack("actor_given")

        base_money = db.actor:money()
        wait_phase("frar_paid")
        local delta = db.actor:money() - base_money
        t.check(delta > 0 and delta < 5000, "frar's pay relayed, the dialog pay not",
                "money delta " .. delta)
        ack("frar_paid")

        wait_phase("give_info")
        -- A -dbg launch already holds it, and a held portion is never re-sent.
        if has_alife_info("debug_mode_flag_on") then
            db.actor:disable_info_portion("debug_mode_flag_on")
            t.wait(1)
        end
        give_info("debug_mode_flag_on")
        give_info(PROBE)
        ack("give_info")

        wait_phase("end")
        if has_alife_info(PROBE) then db.actor:disable_info_portion(PROBE) end
        ack("end")
    end,
}

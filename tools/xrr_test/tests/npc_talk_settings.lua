-- Run with -Peer. An NPC gets its logic settings loaded again, into another ini_file, after
-- the host has cached its talk conditions. The host must ask the new settings.
local NPC = "test_talk_npc"      -- host -> peer: id of the NPC
local STEP = "test_talk_step"    -- host -> peer: "open", "refused", "done"
local ACK = "test_talk_ack"      -- peer -> host: "<step>|<is talking>"

local function peer()
    local players = XrrPlayers()
    for i = 1, players:GetPeerCount() do
        if not players:IsPeerHostAt(i) then return players:GetPeerNicknameAt(i), players:GetPeerLocalIdAt(i) end
    end
end

-- The nearest stalker who talks to the peer by the conditions of a meet section.
local function talker(avatar)
    local found, best
    for id, st in pairs(db.storage) do
        local npc = id ~= avatar and level.object_by_id(id)
        st = npc and IsStalker(npc) and npc:alive() and st
        local mm = st and st.ini and st.ini_filename and st.active_section and st.meet and st.meet.meet_manager
        if mm and mm.a and mm.a.use and mm.a.meet_section ~= "no_meet" and npc:section() ~= "mar_smart_terrain_doc_doctor" then
            local dist = npc:position():distance_to(db.actor:position())
            if (not best or dist < best) and xrr_can_peer_talk(id, avatar) then found, best = id, dist end
        end
    end
    return found, best
end

return {
    save = "29",
    timeout = 240,

    host = function(t)
        local nick, avatar, id, dist
        t.wait_until(function()
            nick, avatar = peer()
            return nick and level.object_by_id(avatar)
        end, 90, "the peer's avatar")
        t.wait(5)
        t.wait_until(function() id, dist = talker(avatar) return id end, 60, "an NPC to talk to")
        local npc, st = level.object_by_id(id), db.storage[id]
        local section = st.meet.meet_manager.a.meet_section or "nil"
        t.log(string.format("%s id=%d %.0f m, %s, meet section %s", npc:section(), id, dist, st.ini_filename, section))

        local function ask() return pcall(xrr_can_peer_talk, id, avatar) end
        local function peer_tries(step)
            XrrPlayers():SetPeerVarOf(nick, STEP, step)
            local answer
            t.wait_until(function()
                answer = XrrPlayers():GetPeerVarOf(nick, ACK):match("^" .. step .. "|(%a+)$")
                return answer
            end, 40, "the peer to try, " .. step)
            return answer == "true"
        end
        XrrPlayers():SetPeerVarOf(nick, NPC, tostring(id))
        t.check(peer_tries("open"), "the peer talks to the NPC")

        local before = st.ini
        t.main(function()
            xr_logic.set_new_scheme_and_logic(npc, st.active_scheme, st.active_section, st.section_logic, st.gulag_name, st.ini_filename)
        end)
        t.check(not rawequal(before, st.ini), "the NPC holds another settings object")
        local ok, answer = ask()
        t.check(ok, "the check runs after the settings were loaded again", answer)

        local loaded = st.ini
        st.ini = create_ini_file("[" .. section .. "]\nuse = false\n")
        ok, answer = ask()
        t.check(ok and answer == false, "settings with use = false refuse the peer", answer)
        t.wait(2)    -- the talk flag goes out twice a second
        t.check(not peer_tries("refused"), "the peer cannot talk to an NPC that refuses")
        st.ini = loaded
        XrrPlayers():SetPeerVarOf(nick, STEP, "done")
    end,

    peer = function(t)
        for _, step in ipairs({ "open", "refused" }) do
            t.wait_until(function() return XrrPlayers():GetPeerVar(STEP) == step end, 120, "the host, " .. step)
            local id = tonumber(XrrPlayers():GetPeerVar(NPC))
            t.wait_until(function() return level.object_by_id(id) end, 30, "the NPC here")
            t.main(function() db.actor:run_talk_dialog(level.object_by_id(id), false) end)
            t.wait(5)
            local talking = db.actor:is_talking()
            t.log(step .. ": talking " .. tostring(talking))
            t.main(function() if db.actor:is_talking() then db.actor:stop_talk() end end)
            t.wait(1)
            XrrPlayers():SetPeerVar(ACK, step .. "|" .. tostring(talking))
        end
        t.wait_until(function() return XrrPlayers():GetPeerVar(STEP) == "done" end, 60, "the host to finish")
    end,
}

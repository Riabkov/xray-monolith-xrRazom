-- Host + peer: doors, buttons and instruments run vanilla and are relayed by wraps.
--   door    a peer's use_callback changes the door's section, and the host follows
--   button  every button's storage has button_action (the __init wrap); a peer press
--           reaches the host's OnPlayerSwitchButton
--   guitar  vanilla use_guitar picks the track; the relay sends that same track
local GO  = "xrr_t_aw_go"    -- peer -> host: "door|<id>|<section>", "button|<id>", "done"
local ACK = "xrr_t_aw_ack"   -- host -> peer: the phase it checked

local function guest_nick()
    local players = XrrPlayers()
    for i = 1, players:GetPeerCount() do
        if not players:IsPeerHostAt(i) then return players:GetPeerNicknameAt(i) end
    end
end

local function section_of(id)
    local st = db.storage[id]
    return st and st.active_section
end

-- Every ph_button storage on the level, and whether each has its action recorded.
local function buttons()
    local out = {}
    for id, st in pairs(db.storage) do
        if st.ph_button then out[#out + 1] = { id = id, ok = st.ph_button.button_action ~= nil } end
    end
    return out
end

local function check_buttons(t, who)
    local list, bad = buttons(), 0
    for _, button in ipairs(list) do if not button.ok then bad = bad + 1 end end
    if #list == 0 then
        t.log(who .. ": no ph_button on this level — button checks skipped")
    else
        t.check(bad == 0, who .. ": every button records its action", bad .. " of " .. #list .. " missing")
    end
    return list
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

local function guitar_sends(t)
    local tracks = {}
    for _, line in ipairs(log_lines(t)) do
        local track = line:match("%[peer%-anim%] send 'guitar_0' .- snd='([^']*)'")
        if track then tracks[#tracks + 1] = track end
    end
    return tracks
end

return {
    save    = "29",
    timeout = 300,

    host = function(t)
        local players = XrrPlayers()
        local nick
        t.wait_until(function()
            nick = guest_nick()
            return nick and nick ~= ""
        end, 90, "the peer's nick")
        check_buttons(t, "host")

        local pressed = {}
        local orig_switch = _G.OnPlayerSwitchButton
        _G.OnPlayerSwitchButton = function(netid, id, state)
            pressed[id] = true
            return orig_switch(netid, id, state)
        end

        local ok, err = pcall(function()
            while true do
                local go
                t.wait_until(function()
                    go = players:GetPeerVarOf(nick, GO)
                    return go ~= "" and go ~= players:GetPeerVarOf(nick, ACK)
                end, 120, "the peer's next phase")
                if go == "done" then break end
                local kind, id, want = go:match("^(%a+)|(%d+)|?(.*)$")
                id = tonumber(id)
                if kind == "door" then
                    t.wait_until(function() return section_of(id) == want end, 10, "door " .. id .. " on the host")
                    t.check(section_of(id) == want, "host door follows the peer's use",
                            tostring(section_of(id)) .. " vs " .. want)
                elseif kind == "button" then
                    t.wait_until(function() return pressed[id] end, 10, "button " .. id .. " on the host")
                    t.check(pressed[id], "a peer button press reached the host")
                end
                players:SetPeerVarOf(nick, ACK, go)
            end
        end)
        _G.OnPlayerSwitchButton = orig_switch
        if not ok then error(err, 0) end

        t.peers_done()
        players:SetPeerVarOf(nick, GO, "")
        players:SetPeerVarOf(nick, ACK, "")
    end,

    peer = function(t)
        local players = XrrPlayers()
        local function phase(go)
            players:SetPeerVar(GO, go)
            t.wait_until(function() return players:GetPeerVar(ACK) == go end, 30, "the host's check of " .. go)
        end

        local door_done = false
        for id, st in pairs(db.storage) do
            local action = st.ph_door and st.ph_door.door_action
            if action and level.object_by_id(id) and not door_done then
                local before = section_of(id)
                t.main(function() action:use_callback() end)
                t.wait(1)
                local after = section_of(id)
                if after and after ~= before then
                    t.log(string.format("door %d: %s -> %s", id, tostring(before), after))
                    phase("door|" .. id .. "|" .. after)
                    door_done = true
                end
            end
        end
        if not door_done then t.fail("no door changed section on a use") end

        local list = check_buttons(t, "peer")
        if #list > 0 then
            local button = db.storage[list[1].id].ph_button.button_action
            t.main(function() button:use_callback() end)
            phase("button|" .. list[1].id)
        end

        local before = #guitar_sends(t)
        t.main(function() itms_manager.use_guitar({ section = function() return "guitar_a" end }) end)
        local sends = guitar_sends(t)
        local track = sends[#sends]
        t.check(#sends == before + 1, "use_guitar sent one loop", (#sends - before) .. " sends")
        t.check(track and track:match("^music\\guitar_%d+$") ~= nil, "the loop carries vanilla's track",
                tostring(track))

        players:SetPeerVar(GO, "done")
        t.wait(2)
        players:SetPeerVar(GO, "")
        players:SetPeerVar(ACK, "")
    end,
}

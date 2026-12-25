-- Run with -Peer. Keep weapon creation separate from the Lua writes so the
-- initial snapshots cannot hide a missing count update. No reload is issued.
local IDS = "test_script_ammo_ids"
local STEP = "test_script_ammo_step"
-- The box is emptied and then filled again: a script may keep it at zero.
local counts = { {3, 5}, {6, 2}, {8, 0}, {0, 8} }

local function peer_name()
    local players = XrrPlayers()
    for i = 1, players:GetPeerCount() do
        if not players:IsPeerHostAt(i) then return players:GetPeerNicknameAt(i) end
    end
end

return {
    save = "29",
    timeout = 180,

    host = function(t)
        local nick, gun, box
        t.wait_until(function()
            nick = peer_name()
            if not nick then return false end
            local a, b = XrrPlayers():GetPeerVarOf(nick, IDS):match("^(%d+),(%d+)$")
            if not a then return false end
            gun, box = level.object_by_id(tonumber(a)), level.object_by_id(tonumber(b))
            return gun and box and gun:parent() and box:parent()
        end, 90, "the peer's pistol and ammunition on the host")
        for i, wanted in ipairs(counts) do
            XrrPlayers():SetPeerVarOf(nick, STEP, tostring(i))
            t.wait_until(function()
                return gun:get_ammo_in_magazine() == wanted[1] and box:ammo_get_count() == wanted[2]
            end, 10, "host magazine/box " .. wanted[1] .. "/" .. wanted[2])
            t.check(gun:get_ammo_in_magazine() + box:ammo_get_count() == 8, "host counts eight rounds")
        end
        XrrPlayers():SetPeerVarOf(nick, STEP, "done")
    end,

    peer = function(t)
        local a = alife_create_item("wpn_pm", db.actor)
        local b = alife_create_item("ammo_9x18_fmj", db.actor)
        if not a or not b then t.fail("could not create the pistol and ammunition") end
        local gun, box
        t.wait_until(function()
            gun, box = level.object_by_id(a.id), level.object_by_id(b.id)
            return gun and box and gun:parent() and box:parent()
        end, 20, "pistol and ammunition in inventory")
        XrrPlayers():SetPeerVar(IDS, a.id .. "," .. b.id)
        for i, wanted in ipairs(counts) do
            t.wait_until(function() return XrrPlayers():GetPeerVar(STEP) == tostring(i) end, 20, "host ready")
            gun:set_ammo_elapsed(wanted[1])
            box:ammo_set_count(wanted[2])
            t.check(gun:get_ammo_in_magazine() == wanted[1] and box:ammo_get_count() == wanted[2],
                "peer magazine/box " .. wanted[1] .. "/" .. wanted[2])
        end
        t.wait_until(function() return XrrPlayers():GetPeerVar(STEP) == "done" end, 20, "host confirmed all changes")
    end,
}

-- Host + peer: a host save load is a cut for the peer's own reports. The peer sets
-- KEY1, the host saves, the peer sets KEY2 and the host loads at once, so KEY2 rides
-- the peer's flush at the DETACH LOAD_LEVEL. Back in the loaded world the host's
-- record must hold KEY1 and not KEY2. The host's log shows the gate:
-- "reports from the discarded timeline were dropped" with a count of at least 1.
local KEY1  = "xrr_t_cut_1"        -- peer actor pstor, in the save
local KEY2  = "xrr_t_cut_2"        -- peer actor pstor, set after the save
local PHASE = "xrr_test_phase"     -- host-only marker, "saved" inside the test save
local STEP  = "xrr_test_step"      -- peer -> host: "key1" / "key2"
local GO    = "xrr_test_go"        -- host -> peer: "1" = set KEY2 now
local CHECK = "xrr_test_check"     -- host -> peer: "1" = run the post-load checks
local DONE  = "xrr_test_done"      -- peer -> host: "ok" or what failed
local SAVE_CUT   = "xrr_test_cut"
local SAVE_AFTER = "xrr_test_cut_after"

local function obj(id) return id and level.object_by_id(id) end

-- The roster calls are 1-based.
local function peer_nick_and_avatar()
    local players = XrrPlayers()
    for i = 1, players:GetPeerCount() do
        if not players:IsPeerHostAt(i) then
            return players:GetPeerNicknameAt(i), players:GetPeerLocalIdAt(i)
        end
    end
end

-- The largest count the gate logged; 0 means KEY2 left before the DETACH and the
-- run proved nothing about the gate. flush() only asks the logger thread to write.
local function discarded_reports(t)
    flush()
    t.wait(1)
    local file = io.open(getFS():update_path("$logs$", "xray_" .. (os.getenv("USERNAME") or user_name()) .. ".log"), "r")
    if not file then return 0 end
    local largest = 0
    for line in file:lines() do
        local count = tonumber(line:match("(%d+) reports from the discarded timeline were dropped"))
        if count and count > largest then largest = count end
    end
    file:close()
    return largest
end

local function read_sidecar(save)
    local file = io.open(getFS():update_path("$game_saves$", "") .. save .. ".xrr_peers", "rb")
    if not file then return nil end
    local data = file:read("*a")
    file:close()
    return data
end

return {
    save         = "29",
    timeout      = 400,
    join_timeout = 400,
    reloads      = true,

    host = function(t)
        local players = XrrPlayers()
        local nick, avatar
        t.wait_until(function()
            nick, avatar = peer_nick_and_avatar()
            return nick and nick ~= "" and obj(avatar)
        end, 120, "the peer's avatar")

        if players:GetPeerVarOf(nick, PHASE) ~= "saved" then
            t.wait_until(function() return players:GetPeerVarOf(nick, STEP) == "key1" end, 60, "the peer's KEY1")
            t.wait(12)   -- past the peer's 5 s pstor report period
            players:SetPeerVarOf(nick, PHASE, "saved")
            t.cmd("save " .. SAVE_CUT)
            players:SetPeerVarOf(nick, GO, "1")
            t.wait_until(function() return players:GetPeerVarOf(nick, STEP) == "key2" end, 60, "the peer's KEY2")
            t.log("loading " .. SAVE_CUT .. " with KEY2 unreported")
            t.cmd("load " .. SAVE_CUT)
            t.wait(1e6)   -- this VM dies with the load
        end

        -- The avatar is back, so the peer's DETACH flush, ahead of its CLIENT_READY
        -- on the wire, has been handled.
        local dropped = discarded_reports(t)
        t.check(dropped >= 1, "the gate dropped the peer's discarded-timeline reports", dropped .. " dropped")
        t.cmd("save " .. SAVE_AFTER)
        local data = read_sidecar(SAVE_AFTER)
        t.check(data ~= nil, "post-load sidecar readable", SAVE_AFTER .. ".xrr_peers")
        if data then
            t.check(data:find(KEY1, 1, true) ~= nil, "loaded record keeps KEY1")
            t.check(data:find(KEY2, 1, true) == nil, "discarded KEY2 not stored over the loaded record")
        end

        players:SetPeerVarOf(nick, CHECK, "1")
        t.wait_until(function() return players:GetPeerVarOf(nick, DONE) ~= "" end, 90, "the peer's verdict")
        t.check(players:GetPeerVarOf(nick, DONE) == "ok", "peer's pstor follows the loaded save", players:GetPeerVarOf(nick, DONE))
        for _, key in ipairs({ PHASE, STEP, GO, CHECK, DONE }) do players:SetPeerVarOf(nick, key, "") end
    end,

    -- KEY1 tells the entries apart: the fixture lacks it, the loaded save restores it.
    peer = function(t)
        local players = XrrPlayers()
        if load_var(db.actor, KEY1) == nil then
            save_var(db.actor, KEY1, "a")
            players:SetPeerVar(STEP, "key1")
            t.wait_until(function() return players:GetPeerVar(GO) == "1" end, 120, "the host's save")
            save_var(db.actor, KEY2, "b")
            players:SetPeerVar(STEP, "key2")
            t.wait(1e6)   -- the host loads; this VM dies with the DETACH
        end

        t.wait_until(function() return players:GetPeerVar(CHECK) == "1" end, 120, "the host's post-load check")
        local v1, v2 = load_var(db.actor, KEY1), load_var(db.actor, KEY2)
        local verdict = (v1 == "a" and v2 == nil) and "ok"
            or string.format("KEY1=%s KEY2=%s", tostring(v1), tostring(v2))
        t.check(verdict == "ok", "peer restored from the loaded save", verdict)
        save_var(db.actor, KEY1, nil)
        players:SetPeerVar(DONE, verdict)
        t.wait(3)
    end,
}

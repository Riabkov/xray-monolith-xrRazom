-- Host + peer: the peer's smart visits raise actor_on_interaction and ride the
-- stats blob, legacy two-field blobs included; identical use-intent requests join
-- one poll, a different state sends its own; the avatar's PDA rank name comes from
-- the stalker table. The linked-box pickup refusals need Hideout Furniture and
-- are checked by hand.
local VERB = "xrr_test:use"

local function avatar_of_peer()
    local players = XrrPlayers()
    for i = 1, players:GetPeerCount() do
        if not players:IsPeerHostAt(i) then
            local id = players:GetPeerLocalIdAt(i)
            local object = id and id ~= -1 and level.object_by_id(id)
            if object then return object end
        end
    end
end

-- Built from game_relations.ltx without ranks.get_obj_rank_name, the code under test.
local function stalker_rank_name(rank)
    local rank_table = {}
    local max_name = ranks.parse_ranks(ini_sys:r_string_ex("game_relations", "rating"), rank_table)
    return ranks.get_rank_name(rank, rank_table) or max_name
end

-- Sends are counted, not made: the verb is not registered on the host.
local function with_sends(fn)
    local sent = {}
    local real = _G.XrrWorld
    _G.XrrWorld = function()
        return { SendUseIntent = function(_, verb, id, state, args)
            sent[#sent + 1] = string.format("%s:%s:%s:%s", verb, id, state, args)
        end }
    end
    local ok, err = pcall(fn)
    _G.XrrWorld = real
    if not ok then error(err, 0) end
    return sent
end

local function test_use_intent(t)
    local value, other = nil, nil
    local function resolve() return value end
    local calls = { a = 0, b = 0, d = 0 }
    local got = {}
    local function first_waiter(answer) calls.a = calls.a + 1; got.a = answer end
    local function second_waiter(answer) calls.b = calls.b + 1; got.b = answer end
    local function other_waiter() calls.d = calls.d + 1 end

    -- A poll on another key that must survive B's early settle.
    with_sends(function()
        xrr_use_intent.request{ verb = VERB, obj_id = 2, state = 1,
            resolve = function() return other end, on_ready = other_waiter, timeout_ms = 8000 }
    end)

    local sent = with_sends(function()
        xrr_use_intent.request{ verb = VERB, obj_id = 1, state = 1, resolve = resolve, on_ready = first_waiter }
        xrr_use_intent.request{ verb = VERB, obj_id = 1, state = 1, resolve = resolve, on_ready = second_waiter }
    end)
    t.check(#sent == 1, "identical requests send once", table.concat(sent, " "))
    t.check(xrr_use_intent.is_inflight(VERB, 1), "is_inflight while polling")

    value = 42
    t.wait_until(function() return calls.a == 1 and calls.b == 1 end, 5, "both waiters")
    t.check(got.a == 42 and got.b == 42, "both waiters get the answer",
            tostring(got.a) .. "/" .. tostring(got.b))
    t.check(not xrr_use_intent.is_inflight(VERB, 1), "not in flight after the answer")

    -- B: a repeat that resolves at once settles the armed poll, and a waiter runs once.
    value, calls.a = nil, 0
    with_sends(function()
        xrr_use_intent.request{ verb = VERB, obj_id = 1, state = 1, resolve = resolve, on_ready = first_waiter }
    end)
    value = 7
    with_sends(function()
        xrr_use_intent.request{ verb = VERB, obj_id = 1, state = 1, resolve = resolve, on_ready = first_waiter }
    end)
    t.wait(2)
    t.check(calls.a == 1, "a settled poll does not fire again", "calls " .. calls.a)

    other = true
    t.wait_until(function() return calls.d == 1 end, 5, "the other key's poll after the early settle")

    -- C: a different state is a different request; other args under a live poll
    -- (hf:place re-placing the same item elsewhere) send nothing and wait for nothing.
    value = nil
    local args_calls = 0
    sent = with_sends(function()
        xrr_use_intent.request{ verb = VERB, obj_id = 3, state = 1, resolve = resolve, timeout_ms = 1000 }
        xrr_use_intent.request{ verb = VERB, obj_id = 3, state = 0, resolve = resolve, timeout_ms = 1000 }
        xrr_use_intent.request{ verb = VERB, obj_id = 3, state = 1, args = "elsewhere",
            resolve = resolve, on_ready = function() args_calls = args_calls + 1 end, timeout_ms = 1000 }
    end)
    t.check(#sent == 2, "a different state sends, other args under a live poll do not",
            table.concat(sent, " "))
    value = 1
    t.wait(2)
    t.check(args_calls == 0, "other args do not get the live poll's answer", "calls " .. args_calls)
end

local function test_smart_visit(t)
    local id = smart_terrain.nearest_to_actor_smart.id
    local se = id and alife_object(id)
    if not se then return t.fail("no online smart near the peer") end
    local name = se:name()
    game_statistics.actor_visited_smarts[name] = nil

    if se.dist_to_actor > 50 then
        db.actor:set_actor_position(level.vertex_position(se.m_level_vertex_id))
    end
    t.wait_until(function() return game_statistics.has_actor_visited_smart(name) end, 20,
                 "a visit to " .. name)

    local blob = xrr_net_client.xrr_collect_stats_blob()
    local smarts = blob:match("^[^|]*|[^|]*|(.*)$") or ""
    t.check(("," .. smarts .. ","):find("," .. name .. ",", 1, true) ~= nil,
            "the stats blob carries the visit", smarts)

    game_statistics.actor_visited_smarts[name] = nil
    OnPeerStatsRestore(blob)
    t.check(game_statistics.has_actor_visited_smart(name), "the restore brings the visit back")

    game_statistics.actor_visited_smarts[name] = nil
    local legacy = blob:match("^([^|]*|[^|]*)")
    local ok, err = pcall(OnPeerStatsRestore, legacy)
    t.check(ok, "a two-field blob still restores", tostring(err))
    t.check(not game_statistics.has_actor_visited_smart(name), "a two-field blob adds no visit")
    game_statistics.actor_visited_smarts[name] = true
end

return {
    save    = "29",
    timeout = 300,

    host = function(t)
        local av
        t.wait_until(function() av = avatar_of_peer(); return av ~= nil end, 90, "the peer's avatar")
        local want = stalker_rank_name(av:character_rank())
        local got = ranks.get_obj_rank_name(av)
        t.check(got == want, "the avatar's rank name is a stalker rank", got .. " vs " .. want)
    end,

    peer = function(t)
        test_use_intent(t)
        test_smart_visit(t)
    end,
}

-- Host only: xrr_with holds a global for the call and puts back what was there, when
-- the function returns and when it throws, nested or not, and passes pcall's results.
local FLAG = "xrr_t_scope_flag"

return {
    save    = "29",
    timeout = 30,

    host = function(t)
        t.defer(function() _G[FLAG] = nil end)
        _G[FLAG] = "outer"

        local seen
        local ok, first, second = xrr_with(FLAG, true, function(left, right)
            seen = _G[FLAG]
            return left + right, "tail"
        end, 2, 3)
        t.check(seen == true, "the value holds inside the call", tostring(seen))
        t.check(ok == true and first == 5 and second == "tail", "pcall's results pass through",
                tostring(ok) .. " " .. tostring(first) .. " " .. tostring(second))
        t.check(_G[FLAG] == "outer", "the previous value is back after a return", tostring(_G[FLAG]))

        local thrown_ok, err = xrr_with(FLAG, 42, function() error("xrr_test: scope throws", 0) end)
        t.check(thrown_ok == false and err == "xrr_test: scope throws", "the error comes back as pcall's",
                tostring(thrown_ok) .. " " .. tostring(err))
        t.check(_G[FLAG] == "outer", "the previous value is back after a throw", tostring(_G[FLAG]))

        local inner_seen, after_inner
        xrr_with(FLAG, "middle", function()
            xrr_with(FLAG, "inner", function()
                inner_seen = _G[FLAG]
                error("xrr_test: inner throws", 0)
            end)
            after_inner = _G[FLAG]
        end)
        t.check(inner_seen == "inner" and after_inner == "middle", "a nested scope restores the outer value",
                tostring(inner_seen) .. " / " .. tostring(after_inner))
        t.check(_G[FLAG] == "outer", "the outermost value is back after both", tostring(_G[FLAG]))

        _G[FLAG] = nil
        xrr_with(FLAG, true, function() end)
        t.check(_G[FLAG] == nil, "an unset global stays unset", tostring(_G[FLAG]))
    end,
}

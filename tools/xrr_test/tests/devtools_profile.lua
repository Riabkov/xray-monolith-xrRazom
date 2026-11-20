-- Anomaly DevTools (build.ps1 -Mod devtools) on our build: it loads from its archive,
-- profiles a module set for a while, and exports. Logs the top functions by total time;
-- the CSV and .folded flamegraph land in the role's appdata\logs.
-- -ExtraArgs "-xrr_prof_sec N -xrr_prof_mods a,b" override the window and the module set.
local SEC  = tonumber(command_line():match("%-xrr_prof_sec%s+(%d+)")) or 60
local MODS = command_line():match("%-xrr_prof_mods%s+([%w_,]+)")
local TOP  = 15

-- xr_logic indexes xr_conditions / xr_effects by name each logic tick, so the wrappers
-- see those calls; anything handed to RegisterScriptCallback by reference is invisible.
local function module_set()
    if MODS then
        local list = {}
        for module in MODS:gmatch("[^,]+") do list[#list + 1] = module end
        return list
    end
    local list = { "xr_conditions", "xr_effects", "xr_logic" }
    for _, module in ipairs(devtools_profiler.discover_modules()) do
        if module:find("^xrr_") then list[#list + 1] = module end
    end
    return list
end

local function line_count(path)
    local file = io.open(path, "r")
    if not file then return 0 end
    local count = 0
    for _ in file:lines() do count = count + 1 end
    file:close()
    return count
end

local function profile(t, role)
    local profiler = devtools_profiler
    if not t.check(profiler ~= nil and profiler.enable ~= nil, "devtools_profiler loaded") then
        return t.fail("DevTools is not deployed: build.ps1 -SkipBuild -Mod devtools")
    end
    t.check(profile_timer ~= nil, "profile_timer bound")
    t.wait_until(function() return ImGui and ImGui.Groups and ImGui.Groups.DevTools end, 15,
                 "the DevTools ImGui menu")

    local mods = module_set()
    for _, module in ipairs(mods) do profiler.register_module(module) end
    profiler.enable()
    t.check(profiler.is_enabled(), "profiling enabled",
            string.format("%d modules, %d functions wrapped", #mods, profiler.get_wrapped_function_count()))
    t.log(string.format("profiling %d s: %s", SEC, table.concat(mods, ", ")))

    t.wait(SEC)

    local stats = profiler.get_all_stats()
    local rows = {}
    for name, stat in pairs(stats) do
        if stat.call_count > 0 then rows[#rows + 1] = { name = name, s = stat } end
    end
    table.sort(rows, function(first, second) return first.s.total_ms > second.s.total_ms end)
    t.log(string.format("%d functions called in %d s", #rows, SEC))
    for i = 1, math.min(TOP, #rows) do
        local stat = rows[i].s
        t.log(string.format("TOP %2d %-48s calls %7d  total %9.2f ms  avg %.4f  max %.3f  self %9.2f",
                            i, rows[i].name, stat.call_count, stat.total_ms, stat.avg_ms, stat.max_ms, stat.self_total_ms))
    end

    local cond_calls = 0
    for _, row in ipairs(rows) do
        if row.name:find("^xr_conditions%.") then cond_calls = cond_calls + row.s.call_count end
    end
    t.check(MODS ~= nil or cond_calls > 0, "xr_conditions calls profiled", tostring(cond_calls))
    t.check(profiler.get_safety_stats().skipped_depth == 0, "no call-depth skips",
            tostring(profiler.get_safety_stats().skipped_depth))

    -- $app_data_root$\devtools\, the exports' default folder, is never created by DevTools.
    local base = getFS():update_path("$logs$", "") .. "xrr_devtools_" .. role
    local csv_ok  = profiler.export_to_csv(base .. ".csv")
    local fold_ok = profiler.export_flamegraph(base .. ".folded")
    t.check(csv_ok and line_count(base .. ".csv") > 1, "CSV exported", base .. ".csv")
    t.check(fold_ok and line_count(base .. ".folded") > 0, "flamegraph exported", base .. ".folded")
    -- No profiler.disable(): unwrapping writes back the saved originals over any later patch.
end

return {
    save    = "29",
    timeout = 360,
    host = function(t) profile(t, "host") end,
    peer = function(t) profile(t, "peer") end,
}

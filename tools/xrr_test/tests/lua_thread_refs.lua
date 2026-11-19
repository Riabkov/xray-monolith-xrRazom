-- Host only: a luabind object made inside a coroutine must survive the coroutine.
-- Script windows (a Lua class on CUIScriptWnd) are built in short-lived coroutines and
-- kept in a global, the coroutines are collected and the freed memory reused, then a
-- save load closes the Lua VM, which finalizes the windows. The test passes when the
-- game comes back from that load; a crash in lua_close is the failure.
local RELOADING = "[xrr_test][host] lua_thread_refs: reloading"
local WINDOWS   = 50
local SAVE      = "xrr_test_thread_refs"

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

local function logged(lines, needle)
    for _, line in ipairs(lines) do
        if line:find(needle, 1, true) then return true end
    end
    return false
end

-- The class is declared on the first coroutine too, so its class_rep's references
-- are made on a thread that dies.
local function build_window()
    if not xrr_t_thread_wnd then
        class "xrr_t_thread_wnd" (CUIScriptWnd)
        function xrr_t_thread_wnd:__init() super()
            self.built = true
        end
    end
    xrr_t_thread_windows[#xrr_t_thread_windows + 1] = xrr_t_thread_wnd()
end

-- Same-sized blocks over the freed threads, so a stale lua_State* reads garbage.
local function churn_allocations()
    local keep = {}
    for size = 24, 160 do
        for i = 1, 64 do
            keep[#keep + 1] = string.rep("\255", size) .. i
        end
    end
    _G.xrr_t_thread_churn = keep
end

return {
    save    = "29",
    timeout = 300,
    reloads = true,

    host = function(t)
        if logged(log_lines(t), RELOADING) then
            t.check(#(xrr_t_thread_windows or {}) == 0, "a new Lua VM after the load")
            t.check(true, "the world loaded after the VM holding the windows closed")
            return
        end

        _G.xrr_t_thread_windows = {}
        for i = 1, WINDOWS do
            local thread = coroutine.create(build_window)
            local ok, err = coroutine.resume(thread)
            if not ok then t.fail("window " .. i .. ": " .. tostring(err)) end
        end
        t.check(#xrr_t_thread_windows == WINDOWS, "windows built in their own coroutines",
                #xrr_t_thread_windows .. " built")
        t.check(xrr_t_thread_windows[1].built == true, "the Lua part of a window is reachable")
        collectgarbage("collect")
        collectgarbage("collect")
        churn_allocations()

        t.cmd("save " .. SAVE)
        t.wait(2)
        t.log("lua_thread_refs: reloading")
        for _ = 1, 3 do
            t.cmd("load " .. SAVE)
            t.wait(5)   -- this VM dies with the load
        end
        t.fail("the load of " .. SAVE .. " never started")
    end,
}

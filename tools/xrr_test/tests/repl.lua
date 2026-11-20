-- Interactive session, host (+ peer): each role runs Lua chunks sent by
-- tools\xrr_test\repl.ps1 until one calls stop(). A chunk runs inside the role's
-- coroutine, so it may block on t.wait / t.wait_until.
local DIR = command_line():match("%-xrr_repl%s+\"([^\"]+)\"")

local function read_file(path)
    local file = io.open(path, "r")
    if not file then return nil end
    local text = file:read("*a")
    file:close()
    return text
end

local function show(value, depth)
    if type(value) == "string" then return string.format("%q", value) end
    if type(value) ~= "table" or depth >= 3 then return tostring(value) end
    local keys = {}
    for key in pairs(value) do keys[#keys + 1] = key end
    table.sort(keys, function(first, second) return tostring(first) < tostring(second) end)
    local parts = {}
    for i, key in ipairs(keys) do
        if i > 50 then parts[#parts + 1] = "..." break end
        parts[#parts + 1] = tostring(key) .. "=" .. show(value[key], depth + 1)
    end
    return "{" .. table.concat(parts, ", ") .. "}"
end

local function pack(...) return { n = select("#", ...), ... } end

local function run(t, src, env)
    local lines = {}
    env.print = function(...)
        local packed = pack(...)
        for i = 1, packed.n do packed[i] = tostring(packed[i]) end
        lines[#lines + 1] = table.concat(packed, "\t")
    end
    -- An expression returns its value; a block needs no "return".
    local chunk, err = loadstring("return " .. src, "=repl")
    if not chunk then chunk, err = loadstring(src, "=repl") end
    if not chunk then return false, err, lines end
    setfenv(chunk, env)
    local result = pack(xpcall(chunk, function(failure)
        if type(failure) == "table" then return "test failure (FAIL line in the log)" end
        return debug.traceback(tostring(failure), 2)
    end))
    if not result[1] then return false, result[2], lines end
    local vals = {}
    for i = 2, result.n do vals[#vals + 1] = show(result[i], 0) end
    if #vals > 0 then lines[#lines + 1] = "=> " .. table.concat(vals, ", ") end
    return true, nil, lines
end

local function serve(t)
    if not DIR then t.fail("no -xrr_repl channel on the command line") end
    local cmd_path, reply_path = DIR .. "\\cmd.lua", DIR .. "\\reply.txt"
    local stopped = false
    local env = setmetatable({ t = t, stop = function() stopped = true end }, { __index = _G })
    t.log("REPL serving " .. DIR)
    while not stopped do
        local src = read_file(cmd_path)
        local id = src and src:match("^%-%-id=(%d+)")
        if id then
            -- Consumed before it runs: a chunk that rebuilds the VM (level change, save
            -- load) never replies, and the next world must not run it again.
            local cmd_file = io.open(cmd_path, "w")
            if cmd_file then cmd_file:close() end
            t.log("repl #" .. id .. " " .. (src:match("\n([^\r\n]*)") or ""))
            local ok, err, lines = run(t, src, env)
            t.log("repl #" .. id .. (ok and " ok" or (" error: " .. tostring(err))))
            if not ok then lines[#lines + 1] = tostring(err) end
            local reply_file = io.open(reply_path, "w")
            reply_file:write("--id=" .. id .. "\n" .. (ok and "ok" or "error") .. "\n" .. table.concat(lines, "\n") .. "\n--end\n")
            reply_file:close()
        end
        t.wait(0.2)
    end
end

return {
    save    = "29",
    timeout = 3600,
    host = serve,
    peer = serve,
}

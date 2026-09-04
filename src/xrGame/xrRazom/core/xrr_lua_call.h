#pragma once
// Include after pch_script.h — needs full Lua headers for lua_getglobal etc.
#include <cstdio>
#include <cstdlib>

// Push a u64 (e.g., Steam ID) to Lua as a decimal string.
// lua_Number is double — its 53-bit mantissa truncates 64-bit Steam IDs (~57
// bits), so a C++ → Lua → C++ round-trip corrupts the value and subsequent
// lookups dispatch to a non-existent peer. Decimal-string round-trip is exact.
inline void xrr_lua_push_u64_str(lua_State* L, u64 v)
{
    char buf[32];
    snprintf(buf, sizeof(buf), "%llu", static_cast<unsigned long long>(v));
    lua_pushstring(L, buf);
}

// Parse a steam64 decimal string back to u64. Tolerates null/empty.
inline u64 xrr_str_to_u64(const char* s)
{
    return s ? strtoull(s, nullptr, 10) : 0;
}

// Call the function already on top of the stack (below its arguments).
//   nargs    — number of argument values already pushed above the function
//   nresults — number of return values Lua will push after the call
//   ctx      — optional label printed with the error message (may be nullptr)
// Returns true on success; on failure pops the error string and returns false.
// The msgh (message handler) slot is 0: the error object comes back untransformed.
inline bool xrr_lua_pcall(lua_State* L, int nargs, int nresults, const char* ctx = nullptr)
{
    if (lua_pcall(L, nargs, nresults, 0) == 0) return true;
    if (ctx) Msg("[xrRazom] %s: %s", ctx, lua_tostring(L, -1));
    lua_pop(L, 1);
    return false;
}

// Call a zero-arg global collector function and leave its table result on the
// stack. Returns true with the table at -1; returns false with the stack
// balanced when the function is missing, throws, or returns a non-table.
// Shared scaffold of every "Lua collector → wire" emitter (join_sync bulks,
// anomaly/artifact-path sync, achievement/route/encyclopedia join bulks).
inline bool xrr_lua_collect_table(lua_State* L, const char* collector_fn, const char* err_tag)
{
    lua_getglobal(L, collector_fn);
    if (!lua_isfunction(L, -1)) { lua_pop(L, 1); return false; }
    if (!xrr_lua_pcall(L, 0, 1, err_tag)) return false;
    if (!lua_istable(L, -1)) { lua_pop(L, 1); return false; }
    return true;
}

// Call a global predicate fn(arg) and return its boolean result. Missing
// function and Lua errors both come back false (errors logged) — a predicate
// degrades to "no", it never aborts the caller.
inline bool xrr_lua_call_bool(lua_State* L, const char* fn, u32 arg)
{
    lua_getglobal(L, fn);
    if (!lua_isfunction(L, -1)) { lua_pop(L, 1); return false; }
    lua_pushnumber(L, arg);
    if (!xrr_lua_pcall(L, 1, 1, fn)) return false;
    const bool r = lua_toboolean(L, -1) != 0;
    lua_pop(L, 1);
    return r;
}

// Push args first, then call fn by name. Handles not-found and pcall errors.
// "Function not in _G" is silent (returns false) — many callbacks are optional.
// For required callbacks, check the return value and log at the call site.
inline bool xrr_lua_call_safe(lua_State* L, const char* fn, int nargs)
{
    lua_getglobal(L, fn);
    if (!lua_isfunction(L, -1))
    {
        lua_pop(L, 1 + nargs);
        return false;
    }
    lua_insert(L, -(nargs + 1));
    if (lua_pcall(L, nargs, 0, 0) != 0)
    {
        Msg("[xrRazom] Lua error in %s: %s", fn, lua_tostring(L, -1));
        lua_pop(L, 1);
        return false;
    }
    return true;
}

#pragma once
// Include after pch_script.h — needs full Lua headers for lua_getglobal etc.
#include <cerrno>
#include <cstdio>
#include <cstdlib>

// A u64 crosses into Lua as a decimal string: a lua_Number double's 53-bit
// mantissa truncates a ~57-bit Steam ID.
inline void xrr_lua_push_u64_str(lua_State* L, u64 value)
{
    char buf[32];
    snprintf(buf, sizeof(buf), "%llu", static_cast<unsigned long long>(value));
    lua_pushstring(L, buf);
}

inline u64 xrr_str_to_u64(const char* text)
{
    if (!text || *text < '0' || *text > '9') return 0;
    char* end;
    errno = 0;
    const u64 id = std::strtoull(text, &end, 10);
    return *end == '\0' && errno != ERANGE ? id : 0;
}

inline bool xrr_lua_pcall(lua_State* L, int nargs, int nresults, const char* ctx = nullptr)
{
    if (lua_pcall(L, nargs, nresults, 0) == 0) return true;
    if (ctx) Msg("[xrRazom] %s: %s", ctx, lua_tostring(L, -1));
    lua_pop(L, 1);
    return false;
}

// True leaves the table at -1 for the caller to pop; false leaves the stack balanced.
inline bool xrr_lua_collect_table(lua_State* L, const char* collector_fn, const char* err_tag)
{
    lua_getglobal(L, collector_fn);
    if (!lua_isfunction(L, -1)) { lua_pop(L, 1); return false; }
    if (!xrr_lua_pcall(L, 0, 1, err_tag)) return false;
    if (!lua_istable(L, -1)) { lua_pop(L, 1); return false; }
    return true;
}

inline bool xrr_lua_call_bool(lua_State* L, const char* fn, u32 arg)
{
    lua_getglobal(L, fn);
    if (!lua_isfunction(L, -1)) { lua_pop(L, 1); return false; }
    lua_pushnumber(L, arg);
    if (!xrr_lua_pcall(L, 1, 1, fn)) return false;
    const bool result = lua_toboolean(L, -1) != 0;
    lua_pop(L, 1);
    return result;
}

// Push the nargs args first. A missing fn returns false silently: callers of a
// required callback must log it themselves.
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

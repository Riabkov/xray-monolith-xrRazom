#pragma once
// A Lua string array as a join bulk: [u16 count][count × (u16 len + bytes)],
// the same bytes as a run of XrrWriter::w_str.
#include "../core/xrr_buf.h"
#include "../core/xrr_lua_call.h"
#include "../net/xrr_net_rpc.h"

// `collector` is a zero-arg Lua global returning a flat string array.
// Returns the entries sent; 0 when nothing was sent.
inline int xrr_emit_lua_string_list(HSteamNetConnection conn, XrrMsgType type,
                                    lua_State* L, const char* collector,
                                    const char* err_tag)
{
    if (!xrr_lua_collect_table(L, collector, err_tag)) return 0;

    const int count = static_cast<int>(lua_objlen(L, -1));
    if (count <= 0) { lua_pop(L, 1); return 0; }

    XrrWriter writer;
    writer.w_u16(static_cast<u16>(count));
    for (int i = 1; i <= count; ++i)
    {
        lua_rawgeti(L, -1, i);
        size_t len = 0;
        const char* text = lua_tolstring(L, -1, &len);
        // A raw write keeps Lua's byte length; w_str would strlen.
        const u16 wlen = text ? static_cast<u16>(len) : 0;
        writer.w_u16(wlen);
        if (wlen) writer.w_raw(text, wlen);
        lua_pop(L, 1);
    }
    lua_pop(L, 1);  // result table

    XrrRpcDispatcher::send_reliable(conn, type, writer.buf);
    return count;
}

// Hands the array to global `handler(array)`; returns the wire count.
// skip_when_empty makes a zero count a no-op, with no Lua call.
inline u16 xrr_apply_lua_string_list(XrrReader& rd, lua_State* L,
                                     const char* handler, bool skip_when_empty)
{
    const u16 count = rd.r_u16();
    if (skip_when_empty && count == 0) return 0;

    lua_createtable(L, count, 0);
    for (u16 i = 0; i < count && rd.good(); ++i)
    {
        XrrStrView text = rd.r_str();
        lua_pushlstring(L, text.ptr, text.len);
        lua_rawseti(L, -2, i + 1);
    }
    // stack: array — sole arg for the handler

    if (!xrr_lua_call_safe(L, handler, 1))
        Msg("![xrRazom] %s Lua call failed (handler missing?)", handler);
    return count;
}

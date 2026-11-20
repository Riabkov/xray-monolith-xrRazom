#include "stdafx.h"
#include "pch_script.h"
#include "xrr_route_sync.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_net_rpc.h"
#include "../net/xrr_dispatch_ctx.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_lua_call.h"

// Thin transport: route state (opened_routes flag, per-route mlr pstor) lives in Lua.

namespace XrrRouteSync
{

void emit_join_bulk(HSteamNetConnection conn, u64 netid, lua_State* L)
{
    lua_getglobal(L, "xrr_collect_open_routes");
    if (!lua_isfunction(L, -1)) { lua_pop(L, 1); return; }
    if (!xrr_lua_pcall(L, 0, 1, "JoinRoutes: collector")) return;
    if (!lua_istable(L, -1)) { lua_pop(L, 1); return; }
    // stack: result table

    lua_getfield(L, -1, "opened_routes");
    const bool opened = lua_toboolean(L, -1) != 0;
    lua_pop(L, 1);

    lua_getfield(L, -1, "routes");                 // stack: result, routes
    const int count = lua_istable(L, -1) ? static_cast<int>(lua_objlen(L, -1)) : 0;

    if (!opened && count <= 0) { lua_pop(L, 2); return; }  // nothing to send

    XrrWriter writer;
    writer.w_bool(opened);
    writer.w_u16(static_cast<u16>(count));
    for (int i = 1; i <= count; ++i)
    {
        lua_rawgeti(L, -1, i);                     // stack: result, routes, pair
        if (lua_istable(L, -1))
        {
            for (int pair_index = 1; pair_index <= 2; ++pair_index)
            {
                lua_rawgeti(L, -1, pair_index);             // pair[pair_index]
                size_t len = 0;
                const char* text = lua_tolstring(L, -1, &len);
                const u16 wlen = static_cast<u16>(len);
                writer.w_u16(wlen);
                if (wlen) writer.w_raw(text, wlen);
                lua_pop(L, 1);
            }
        }
        else
        {
            writer.w_u16(0); writer.w_u16(0);                // malformed — keep count aligned
        }
        lua_pop(L, 1);                             // pop pair
    }
    lua_pop(L, 2);                                 // pop routes + result table

    XrrRpcDispatcher::send_reliable(conn, XrrMsgType::JOIN_ROUTES, writer.buf);
    Msg("[xrRazom] SyncJoinRoutes: opened=%d, %d route(s) -> peer %llu",
        opened ? 1 : 0, count, netid);
}

void handle_join_bulk(XrrReader& rd, lua_State* L)
{
    const bool opened = rd.r_bool();
    const u16  count  = rd.r_u16();

    lua_pushboolean(L, opened ? 1 : 0);            // arg1: opened
    lua_createtable(L, count, 0);                  // arg2: pairs array
    for (u16 i = 0; i < count && rd.good(); ++i)
    {
        XrrStrView map1 = rd.r_str();
        XrrStrView map2 = rd.r_str();
        lua_createtable(L, 2, 0);
        lua_pushlstring(L, map1.ptr, map1.len); lua_rawseti(L, -2, 1);
        lua_pushlstring(L, map2.ptr, map2.len); lua_rawseti(L, -2, 2);
        lua_rawseti(L, -2, i + 1);
    }
    // stack: opened, pairs — args for OnRouteBulk(opened, pairs)

    if (!xrr_lua_call_safe(L, "OnRouteBulk", 2))
        Msg("![xrRazom] OnRouteBulk Lua call failed (handler missing?)");
    else
        Msg("[xrRazom] OnRouteBulk: opened=%d, applied %u route(s)",
            opened ? 1 : 0, count);
}

void send_opened(XrrNetManager* mgr, pcstr map1, pcstr map2, bool no_msg, HSteamNetConnection originator)
{
    if (!map1 || !*map1 || !map2 || !*map2) return;
    XrrWriter writer;
    writer.w_u16(1);          // count
    writer.w_str(map1);
    writer.w_str(map2);
    writer.w_bool(no_msg);
    mgr->route_any_to_any(XrrMsgType::ROUTE_OPENED, writer.buf, originator);
}

// XrrStrView points into the inbound packet: valid for this frame only.
struct OpenedPair { XrrStrView first, second; bool no_msg; };

static void apply_opened(XrrReader& rd, lua_State* L, u16 count, xr_vector<OpenedPair>& pairs)
{
    pairs.reserve(count);

    for (u16 i = 0; i < count && rd.good(); ++i)
    {
        XrrStrView map1 = rd.r_str();
        XrrStrView map2 = rd.r_str();
        const bool no_msg = rd.r_bool();
        pairs.push_back({ map1, map2, no_msg });

        lua_pushlstring(L, map1.ptr, map1.len);
        lua_pushlstring(L, map2.ptr, map2.len);
        lua_pushboolean(L, no_msg ? 1 : 0);
        if (!xrr_lua_call_safe(L, "OnRouteOpened", 3))
            Msg("![xrRazom] OnRouteOpened: Lua call failed (handler missing?)");
    }
}

void handle_opened(XrrUp& up)
{
    const u16 count = up.rd.r_u16();
    if (count == 0) return;

    xr_vector<OpenedPair> pairs;
    apply_opened(up.rd, up.L, count, pairs);

    for (const auto& pr : pairs)
    {
        char map1[64], map2[64];
        xrr_copy_strview(map1, pr.first);
        xrr_copy_strview(map2, pr.second);
        send_opened(&up.host.net, map1, map2, pr.no_msg, up.conn);
    }

    Msg("[xrRazom] RouteOpened: applied %u route(s) (host=%d sender=%u)",
        count, 1, static_cast<unsigned>(up.conn));
}

void handle_opened(XrrDown& down)
{
    const u16 count = down.rd.r_u16();
    if (count == 0) return;

    xr_vector<OpenedPair> pairs;
    apply_opened(down.rd, down.L, count, pairs);

    Msg("[xrRazom] RouteOpened: applied %u route(s) (host=%d sender=%u)",
        count, 0, static_cast<unsigned>(down.conn));
}

}  // namespace XrrRouteSync

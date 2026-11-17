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
    const int n = lua_istable(L, -1) ? static_cast<int>(lua_objlen(L, -1)) : 0;

    if (!opened && n <= 0) { lua_pop(L, 2); return; }  // nothing to send

    XrrWriter w;
    w.w_bool(opened);
    w.w_u16(static_cast<u16>(n));
    for (int i = 1; i <= n; ++i)
    {
        lua_rawgeti(L, -1, i);                     // stack: result, routes, pair
        if (lua_istable(L, -1))
        {
            for (int k = 1; k <= 2; ++k)
            {
                lua_rawgeti(L, -1, k);             // pair[k]
                size_t len = 0;
                const char* s = lua_tolstring(L, -1, &len);
                const u16 wlen = static_cast<u16>(len);
                w.w_u16(wlen);
                if (wlen) w.w_raw(s, wlen);
                lua_pop(L, 1);
            }
        }
        else
        {
            w.w_u16(0); w.w_u16(0);                // malformed — keep count aligned
        }
        lua_pop(L, 1);                             // pop pair
    }
    lua_pop(L, 2);                                 // pop routes + result table

    XrrRpcDispatcher::send_reliable(conn, XrrMsgType::JOIN_ROUTES, w.buf);
    Msg("[xrRazom] SyncJoinRoutes: opened=%d, %d route(s) -> peer %llu",
        opened ? 1 : 0, n, netid);
}

void handle_join_bulk(XrrReader& rd, lua_State* L)
{
    const bool opened = rd.r_bool();
    const u16  count  = rd.r_u16();

    lua_pushboolean(L, opened ? 1 : 0);            // arg1: opened
    lua_createtable(L, count, 0);                  // arg2: pairs array
    for (u16 i = 0; i < count && rd.good(); ++i)
    {
        XrrStrView a = rd.r_str();
        XrrStrView b = rd.r_str();
        lua_createtable(L, 2, 0);
        lua_pushlstring(L, a.ptr, a.len); lua_rawseti(L, -2, 1);
        lua_pushlstring(L, b.ptr, b.len); lua_rawseti(L, -2, 2);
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
    XrrWriter w;
    w.w_u16(1);          // count
    w.w_str(map1);
    w.w_str(map2);
    w.w_bool(no_msg);
    mgr->route_any_to_any(XrrMsgType::ROUTE_OPENED, w.buf, originator);
}

// XrrStrView points into the inbound packet: valid for this frame only.
struct OpenedPair { XrrStrView a, b; bool no_msg; };

static void apply_opened(XrrReader& rd, lua_State* L, u16 count, xr_vector<OpenedPair>& pairs)
{
    pairs.reserve(count);

    for (u16 i = 0; i < count && rd.good(); ++i)
    {
        XrrStrView a = rd.r_str();
        XrrStrView b = rd.r_str();
        const bool no_msg = rd.r_bool();
        pairs.push_back({ a, b, no_msg });

        lua_pushlstring(L, a.ptr, a.len);
        lua_pushlstring(L, b.ptr, b.len);
        lua_pushboolean(L, no_msg ? 1 : 0);
        if (!xrr_lua_call_safe(L, "OnRouteOpened", 3))
            Msg("![xrRazom] OnRouteOpened: Lua call failed (handler missing?)");
    }
}

void handle_opened(XrrUp& c)
{
    const u16 count = c.rd.r_u16();
    if (count == 0) return;

    xr_vector<OpenedPair> pairs;
    apply_opened(c.rd, c.L, count, pairs);

    if (c.conn != k_HSteamNetConnection_Invalid)
    {
        for (const auto& pr : pairs)
        {
            char a[64], b[64];
            xrr_copy_strview(a, pr.a);
            xrr_copy_strview(b, pr.b);
            send_opened(&c.host.net, a, b, pr.no_msg, c.conn);
        }
    }

    Msg("[xrRazom] RouteOpened: applied %u route(s) (host=%d sender=%u)",
        count, 1, static_cast<unsigned>(c.conn));
}

void handle_opened(XrrDown& c)
{
    const u16 count = c.rd.r_u16();
    if (count == 0) return;

    xr_vector<OpenedPair> pairs;
    apply_opened(c.rd, c.L, count, pairs);

    Msg("[xrRazom] RouteOpened: applied %u route(s) (host=%d sender=%u)",
        count, 0, static_cast<unsigned>(c.conn));
}

}  // namespace XrrRouteSync

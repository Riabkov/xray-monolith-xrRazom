#include "stdafx.h"
#include "pch_script.h"
#include "xrr_route_sync.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_net_rpc.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_lua_call.h"

// State (opened_routes flag + per-route discovery) lives entirely in Lua
// (alife_storage_manager + mlr pstor), so this module is a thin transport: a Lua
// collector feeds the join bulk and Lua callbacks apply incoming routes through
// the vanilla txr_routes path.  Loop-freedom is structural — the Lua apply
// callbacks call the SAVED original open_route, never the wrapped one, so an
// applied route never re-enters the outbound wrapper.  Host fan-out for peer-
// originated routes is done explicitly below (send_opened with sender).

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

void send_opened(XrrNetManager* mgr, pcstr map1, pcstr map2, HSteamNetConnection originator)
{
    if (!map1 || !*map1 || !map2 || !*map2) return;
    XrrWriter w;
    w.w_u16(1);          // count
    w.w_str(map1);
    w.w_str(map2);
    mgr->route_any_to_any(XrrMsgType::ROUTE_OPENED, w.buf, originator);
}

void handle_opened(XrrReader& rd, lua_State* L, HSteamNetConnection sender)
{
    auto* mgr = XrrNetManager::get();
    const u16 count = rd.r_u16();
    if (count == 0) return;

    // Collect pairs up front so we can re-broadcast on host after applying.
    // XrrStrView points into the inbound packet buffer — valid for this frame.
    struct Pair { XrrStrView a, b; };
    xr_vector<Pair> pairs;
    pairs.reserve(count);

    for (u16 i = 0; i < count && rd.good(); ++i)
    {
        XrrStrView a = rd.r_str();
        XrrStrView b = rd.r_str();
        pairs.push_back({ a, b });

        lua_pushlstring(L, a.ptr, a.len);
        lua_pushlstring(L, b.ptr, b.len);
        if (!xrr_lua_call_safe(L, "OnRouteOpened", 2))
            Msg("![xrRazom] OnRouteOpened: Lua call failed (handler missing?)");
    }

    // Host fan-out: re-broadcast each pair to every peer except the originator.
    // Peer side has no fan-out (only one connection — host).
    if (mgr && mgr->is_host() && sender != k_HSteamNetConnection_Invalid)
    {
        for (const auto& pr : pairs)
        {
            char a[64], b[64];
            xrr_copy_strview(a, pr.a);
            xrr_copy_strview(b, pr.b);
            send_opened(mgr, a, b, sender);
        }
    }

    Msg("[xrRazom] RouteOpened: applied %u route(s) (host=%d sender=%u)",
        count, mgr && mgr->is_host() ? 1 : 0, static_cast<unsigned>(sender));
}

}  // namespace XrrRouteSync

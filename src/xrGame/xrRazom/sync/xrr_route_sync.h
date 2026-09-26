#pragma once
#include <steam/steamnetworkingtypes.h>

struct lua_State;
struct XrrReader;
class  XrrNetManager;

// Level-transition route accessibility. ui_sr_teleport needs the opened_routes
// flag or the route's mlr pstor entry, both host-only state: JOIN_ROUTES sends
// them at join, ROUTE_OPENED relays each mid-game discovery.

namespace XrrRouteSync
{
    // Host: packs _G.xrr_collect_open_routes() into JOIN_ROUTES; no-op when empty.
    void emit_join_bulk(HSteamNetConnection conn, u64 netid, lua_State* L);

    // Peer receiver for JOIN_ROUTES; applies via _G.OnRouteBulk(opened, pairs).
    void handle_join_bulk(XrrReader& rd, lua_State* L);

    // Either side; applies via _G.OnRouteOpened, and the host relays each pair
    // to every peer but `sender`.
    void handle_opened(XrrReader& rd, lua_State* L, HSteamNetConnection sender);

    // No re-entry guard needed: the Lua apply path calls the saved original
    // open_route, never the wrapper that sends this.
    void send_opened(XrrNetManager* mgr, pcstr map1, pcstr map2,
                     HSteamNetConnection originator = k_HSteamNetConnection_Invalid);
}

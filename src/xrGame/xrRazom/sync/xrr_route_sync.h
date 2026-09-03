#pragma once
#include <steam/steamnetworkingtypes.h>

struct lua_State;
struct XrrReader;
class  XrrNetManager;

// Host-authoritative mirror of level-transition route accessibility.
//
// The vanilla ui_sr_teleport gate (ui_sr_teleport.script:25-31) blocks a
// transition unless the global "Accessible zone" flag
// (alife_storage_manager.get_state().opened_routes) is set, the route is a
// faction default (txr_routes.scan_route — resolved locally per-machine), or
// the route was individually discovered (mlr pstor "routes_<name>").  The flag
// and per-route discovery are otherwise host-only state, so a joining peer hits
// "Unknown path".  This module syncs both.
//
// JOIN_ROUTES  — host → joining peer, Phase B bulk.  u8 opened_routes flag +
//                count × route pair.  Apply is silent (no notification).
// ROUTE_OPENED — any↔any mid-game delta.  Recipients apply via the vanilla
//                txr_routes.open_route path (shows "New path discovered" +
//                sound).  Host additionally re-broadcasts to all peers except
//                the sender.

namespace XrrRouteSync
{
    // Host-side: read Lua _G.xrr_collect_open_routes() (opened_routes flag +
    // discovered route pairs) and emit one JOIN_ROUTES packet to a joining peer.
    // No-op if the collector is missing or there is nothing to send.
    void emit_join_bulk(HSteamNetConnection conn, u64 netid, lua_State* L);

    // Peer-side receiver for JOIN_ROUTES.  Reads u8 opened + u16 count + pairs,
    // builds a Lua array of {map1,map2} tables, and calls
    // _G.OnRouteBulk(opened, pairs).
    void handle_join_bulk(XrrReader& rd, lua_State* L);

    // Bidirectional receiver for ROUTE_OPENED.  Reads u16 count + pairs and
    // calls _G.OnRouteOpened(map1, map2) for each (apply + notify).  On the host
    // it also re-broadcasts each pair to every peer except `sender`.
    void handle_opened(XrrReader& rd, lua_State* L, HSteamNetConnection sender);

    // Outbound ROUTE_OPENED delta; same fan-out as ACHIEVEMENT_EARNED. No reflexive
    // guard needed — the Lua apply path calls the saved original open_route, so
    // it never re-enters the outbound wrapper.
    void send_opened(XrrNetManager* mgr, pcstr map1, pcstr map2,
                     HSteamNetConnection originator = k_HSteamNetConnection_Invalid);
}

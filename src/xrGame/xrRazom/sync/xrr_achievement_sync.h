#pragma once
#include <steam/steamnetworkingtypes.h>

struct lua_State;
struct XrrReader;
class  XrrNetManager;

// Host-authoritative mirror of game_statistics.actor_achievements.
//
// Wire layout for both messages: u16 count + count × sz-prefixed string.
// Both arrive only on the main game tick (drained by XrrRpcDispatcher).
//
// JOIN_ACHIEVEMENTS  — host → joining peer, Phase A bulk.  Apply is silent
//                      (bit-flip only, no news / rank / Bucket 2 rewards).
// ACHIEVEMENT_EARNED — any↔any mid-game delta.  Receiver applies the full
//                      per-actor reward path (news + rank/rep + Bucket 2
//                      cash / faction unlocks).  Host additionally applies
//                      Bucket 3 (host-only world-spawn for "tourist") and
//                      re-broadcasts to all peers except originator.

namespace XrrAchievementSync
{
    // Host-side: collect currently-unlocked achievement names from Lua and
    // emit one JOIN_ACHIEVEMENTS packet to a joining peer.  Calls
    // _G.xrr_collect_achievements_unlocked() in Lua.  No-op if the collector
    // is missing or returns an empty list.
    void emit_join_bulk(HSteamNetConnection conn, u64 netid, lua_State* L);

    // Peer-side receiver for JOIN_ACHIEVEMENTS.  Reads u16 count + names,
    // builds a Lua array, and calls _G.OnAchievementBulk(table).
    void handle_join_bulk(XrrReader& rd, lua_State* L);

    // Bidirectional receiver for ACHIEVEMENT_EARNED.  Reads u16 count + names
    // (currently always 1) and dispatches per recipient role:
    //   host: enters the apply scope, calls _G.OnPeerAchievementEarned(name),
    //         then re-broadcasts to all peers except `sender`.
    //   peer: enters the scope, calls _G.OnAchievementEarned(name).
    void handle_earned(XrrReader& rd, lua_State* L, HSteamNetConnection sender);

    // Outbound ACHIEVEMENT_EARNED delta. originator = the connection it came
    // from (Invalid = locally originated); host broadcasts to all peers except
    // originator, peer sends to the host. Suppressed while the apply scope
    // guards the receive handler's local apply.
    void send_earned(XrrNetManager* mgr, pcstr name,
                     HSteamNetConnection originator = k_HSteamNetConnection_Invalid);

    // True only inside that scope. Lets the Lua earn hook tell a locally-earned
    // achievement from one applied off the wire.
    bool applying_remote();
}

#pragma once
#include <steam/steamnetworkingtypes.h>

struct lua_State;
struct XrrReader;
struct XrrUp;
struct XrrDown;
class  XrrNetManager;

// Host-authoritative mirror of game_statistics.actor_achievements.
// JOIN_ACHIEVEMENTS applies silently; ACHIEVEMENT_EARNED runs the full rewards.

namespace XrrAchievementSync
{
    // Calls _G.xrr_collect_achievements_unlocked(); no-op if missing/empty.
    void emit_join_bulk(HSteamNetConnection conn, u64 netid, lua_State* L);

    // Calls _G.OnAchievementBulk(table).
    void handle_join_bulk(XrrReader& rd, lua_State* L);

    // Applies via _G.OnPeerAchievementEarned (host) or _G.OnAchievementEarned
    // (peer); host re-broadcasts to all peers except the sender.
    void handle_earned(XrrUp& up);
    void handle_earned(XrrDown& down);

    // originator = source connection (Invalid = locally originated).
    // Suppressed while a remote achievement is being applied.
    void send_earned(XrrNetManager* mgr, pcstr name,
                     HSteamNetConnection originator = k_HSteamNetConnection_Invalid);

    // Lets the Lua earn hook tell a local earn from one applied off the wire.
    bool applying_remote();
}

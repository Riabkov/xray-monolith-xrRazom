#pragma once
#include <steam/steamnetworkingtypes.h>

struct lua_State;
struct XrrReader;
struct XrrUp;
struct XrrDown;
class  XrrNetManager;

// Team-shared PDA encyclopedia: notes (which gate craft recipes) and articles.
// State lives in Lua and persists only in the host save.

namespace XrrEncyclopediaSync
{
    // Calls _G.xrr_collect_encyclopedia(); no-op if missing/empty.
    void emit_join_bulk(HSteamNetConnection conn, u64 netid, lua_State* L);

    // Calls _G.OnEncyclopediaBulk(sections).
    void handle_join_bulk(XrrReader& rd, lua_State* L);

    // Calls _G.OnEncyclopediaUnlocked(section) per entry; the host re-broadcasts
    // each to every peer except the sender.
    void handle_unlocked(XrrUp& up);
    void handle_unlocked(XrrDown& down);

    // No reflexive guard needed: the Lua apply calls the saved original
    // unlock fn, so it never re-enters this outbound path.
    void send_unlocked(XrrNetManager* mgr, pcstr section,
                       HSteamNetConnection originator = k_HSteamNetConnection_Invalid);
}

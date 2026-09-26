#pragma once
#include <steam/steamnetworkingtypes.h>

struct lua_State;
struct XrrReader;
class  XrrNetManager;

// MUTANT_LOOT — host-authoritative loot from a dead mutant.

// peer → host: asks for the open-lock and the stored loot. Returns false for a
// corpse that isn't mirrored; the caller keeps vanilla's local path.
bool xrr_mutant_loot_send_request(XrrNetManager* mgr, u16 local_corpse_id);

// peer → host on UI close: sends the remaining table and releases the lock. The
// caller stages the table Lua-side first, for xrr_get_mutant_close_table to return.
void xrr_mutant_loot_send_close(XrrNetManager* mgr, u16 local_corpse_id, bool more_loot);

// host → peers: the looted flag changed outside a peer's own loot UI.
void xrr_mutant_loot_send_looted_edge(XrrNetManager* mgr, u16 host_corpse_id, bool looted);

// Inbound: all four sub-actions, both roles.
void xrr_handle_mutant_loot(lua_State* L, XrrReader& rd, HSteamNetConnection sender);

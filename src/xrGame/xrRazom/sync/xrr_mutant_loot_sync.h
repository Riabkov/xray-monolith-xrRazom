#pragma once
#include <steam/steamnetworkingtypes.h>

struct lua_State;
struct XrrReader;
class  XrrNetManager;

// MUTANT_LOOT — host-authoritative loot from a dead mutant. Module overview in
// the .cpp; wire spec and the XRR_MLOOT_* sub-action bytes in xrr_net_rpc.h.

// peer → host: take the open-lock on a dead mutant mirror and get the host's
// rolled loot table back (STATE). Returns false when the corpse is not one of
// ours (crow / peer-local corpse) — the caller falls back to the untouched
// vanilla local path.
bool xrr_mutant_loot_send_request(XrrNetManager* mgr, u16 local_corpse_id);

// peer → host: UI closed — write the remaining table back and release the
// lock. The table is staged Lua-side (xrr_get_mutant_close_table returns and
// clears it) because the wire shape is a pstor blob serialized off the stack.
void xrr_mutant_loot_send_close(XrrNetManager* mgr, u16 local_corpse_id, bool more_loot);

// host → all peers: the corpse's looted flag changed outside a peer's own UI
// session (host player / host NPC looted it, or a close/disconnect released
// the lock with loot remaining) — peers mirror the flag locally.
void xrr_mutant_loot_send_looted_edge(XrrNetManager* mgr, u16 host_corpse_id, bool looted);

// Inbound: all four sub-actions, both roles.
void xrr_handle_mutant_loot(lua_State* L, XrrReader& rd, HSteamNetConnection sender);

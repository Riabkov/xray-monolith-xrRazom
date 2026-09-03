#pragma once
#include "xrr_net_rpc.h"   // XrrMsgType

struct lua_State;
struct XrrReader;
class  XrrNetManager;

// Host-authoritative NPC inventory domain: container open/snapshot, NPC lock,
// NPC flags and mutant-corpse loot. Readers and writers both live in
// xrr_rpc_npc_trade.cpp, beside each other.

// Inbound dispatch for this domain's rows; false = the message is not ours.
bool xrr_dispatch_npc_trade_msg(lua_State* L, XrrMsgType type, XrrReader& rd,
                                HSteamNetConnection sender);

// ITEM_INTENT sub-ops routed here by the op byte (see xrr_net_rpc.cpp).
void xrr_handle_container_intent(lua_State* L, u8 op, XrrReader& rd,
                                 HSteamNetConnection sender);
void xrr_handle_trader_intent(u8 op, XrrReader& rd, HSteamNetConnection sender);

// ── MUTANT_LOOT writers (wire spec + sub-action bytes in xrr_net_rpc.h) ────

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

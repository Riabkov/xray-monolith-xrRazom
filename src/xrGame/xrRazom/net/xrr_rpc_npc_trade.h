#pragma once
#include "xrr_net_rpc.h"
#include "xrr_dispatch_ctx.h"

struct lua_State;
struct XrrReader;

// Inbound surface of the host-authoritative NPC inventory domain: container
// open/snapshot, NPC lock and NPC flags.

// false = the message is not ours.
bool xrr_dispatch_npc_trade_msg(lua_State* L, XrrMsgType type, XrrReader& rd,
                                HSteamNetConnection sender);
bool xrr_dispatch_npc_trade_up  (XrrMsgType type, XrrUp& c);
bool xrr_dispatch_npc_trade_down(XrrMsgType type, XrrDown& c);

// ITEM_INTENT sub-ops, by op byte.
void xrr_handle_container_intent(lua_State* L, u8 op, XrrReader& rd,
                                 HSteamNetConnection sender);
void xrr_handle_trader_intent(u8 op, XrrReader& rd, HSteamNetConnection sender);

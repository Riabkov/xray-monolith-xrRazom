#pragma once
#include "xrr_net_rpc.h"
#include "xrr_dispatch_ctx.h"

struct lua_State;
struct XrrReader;

// Inbound surface of the host-authoritative NPC inventory domain: container
// open/snapshot, NPC lock and NPC flags.

// false = the message is not ours.
bool xrr_dispatch_npc_trade_up  (XrrMsgType type, XrrUp& up);
bool xrr_dispatch_npc_trade_down(XrrMsgType type, XrrDown& down);

// ITEM_INTENT sub-ops, by op byte.
void xrr_handle_container_intent(u8 op, XrrUp& up);
void xrr_handle_trader_intent(u8 op, XrrUp& up);

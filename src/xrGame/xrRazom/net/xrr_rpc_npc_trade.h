#pragma once
#include "xrr_net_rpc.h"   // XrrMsgType

struct lua_State;
struct XrrReader;

// Host-authoritative NPC inventory domain: container open/snapshot, NPC lock
// and NPC flags. The reply writes each handler makes sit in the handler,
// so this header is the domain's inbound surface.

// Inbound dispatch for this domain's rows; false = the message is not ours.
bool xrr_dispatch_npc_trade_msg(lua_State* L, XrrMsgType type, XrrReader& rd,
                                HSteamNetConnection sender);

// ITEM_INTENT sub-ops routed here by the op byte (see xrr_net_rpc.cpp).
void xrr_handle_container_intent(lua_State* L, u8 op, XrrReader& rd,
                                 HSteamNetConnection sender);
void xrr_handle_trader_intent(u8 op, XrrReader& rd, HSteamNetConnection sender);

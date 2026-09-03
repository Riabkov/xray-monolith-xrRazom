#pragma once
#include "xrr_net_rpc.h"   // XrrMsgType

struct lua_State;
struct XrrReader;
class  XrrNetManager;

// The local player's own replication: PLAYER_STATE / EQUIPPED / INVENTORY, the
// gesture and push channels, and the peer-to-peer money transfer. Readers live
// in xrr_rpc_player_sync.cpp.

// Inbound dispatch for this domain's rows; false = the message is not ours.
bool xrr_dispatch_player_sync_msg(lua_State* L, XrrMsgType type, XrrReader& rd,
                                  HSteamNetConnection sender, const xr_vector<u8>& raw);

// MONEY_TRANSFER, local actor -> another player. Clamps to the local balance,
// deducts, then sends; returns what was actually sent, 0 = nothing happened.
// A host caller verifies the target's connection BEFORE deducting: its own
// sends have no refund leg.
u32 xrr_player_send_money_transfer(XrrNetManager* mgr, u64 target_netid, u32 amount);

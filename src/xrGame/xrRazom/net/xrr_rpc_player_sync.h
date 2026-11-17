#pragma once
#include "xrr_net_rpc.h"
#include "xrr_dispatch_ctx.h"

struct lua_State;
struct XrrReader;
class  XrrNetManager;
enum class XrrGestureEdge : u8;

// The local player's own replication: PLAYER_STATE / EQUIPPED / INVENTORY, the
// gesture and push channels, and the peer-to-peer money transfer.

// false = the message is not this domain's.
bool xrr_dispatch_player_sync_msg(lua_State* L, XrrMsgType type, XrrReader& rd,
                                  HSteamNetConnection sender, const xr_vector<u8>& raw);
bool xrr_dispatch_player_sync_up  (XrrMsgType type, XrrUp& c);
bool xrr_dispatch_player_sync_down(XrrMsgType type, XrrDown& c);

// PEER_ANIM: five entry points that differ only in the flag word.
void xrr_player_send_anim(XrrNetManager* mgr, pcstr motion, float duration, pcstr sound);
void xrr_player_send_anim_item(XrrNetManager* mgr, pcstr motion, float duration, pcstr sound, pcstr item);
void xrr_player_send_anim_torso_item(XrrNetManager* mgr, pcstr motion, float duration, pcstr sound, pcstr item);
void xrr_player_send_anim_loop_item(XrrNetManager* mgr, pcstr motion, float duration, pcstr sound, pcstr item);
void xrr_player_send_anim_cancel(XrrNetManager* mgr);

// An edge of the phased clip set <base>_in / _idle / _out / _action / _action_out.
void xrr_player_send_phased(XrrNetManager* mgr, pcstr base, XrrGestureEdge edge);

// Clamps to the local balance and deducts it; returns the amount sent, 0 = none.
u32 xrr_player_send_money_transfer(XrrNetManager* mgr, u64 target_netid, u32 amount);

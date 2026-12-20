#pragma once
#include "xrr_net_rpc.h"
#include "xrr_dispatch_ctx.h"

struct lua_State;
struct XrrReader;
class  XrrNetManager;
enum class XrrGestureEdge : u8;

// The local player's own replication: PLAYER_STATE / EQUIPPED / INVENTORY, the
// gesture and push channels, and the peer-to-peer money transfer.

// Kind byte for MONEY_TRANSFER.
enum XrrMoneyTransferKind : u8
{
    XRR_MONEY_SEND   = 0x00,  // sender → host (→ target)
    XRR_MONEY_REFUND = 0x01,  // host → original sender: target unreachable, credit back
};

// false = the message is not this domain's.
bool xrr_dispatch_player_sync_up(XrrMsgType type, XrrUp& up);
bool xrr_dispatch_player_sync_down(XrrMsgType type, XrrDown& down);

// PEER_ANIM: five entry points that differ only in the flag word.
void xrr_player_send_anim(XrrNetManager* mgr, pcstr motion, float duration, pcstr sound);
void xrr_player_send_anim_item(XrrNetManager* mgr, pcstr motion, float duration, pcstr sound, pcstr item);
void xrr_player_send_anim_torso_item(XrrNetManager* mgr, pcstr motion, float duration, pcstr sound, pcstr item);
void xrr_player_send_anim_loop_item(XrrNetManager* mgr, pcstr motion, float duration, pcstr sound, pcstr item);
void xrr_player_send_anim_cancel(XrrNetManager* mgr);

// An edge of a phased gesture (XrrPhasedGesture); the sound plays at the avatar.
void xrr_player_send_phased(XrrNetManager* mgr, pcstr base, XrrGestureEdge edge, pcstr sound = "");

// Clamps to the local balance and deducts it; returns the amount sent, 0 = none.
u32 xrr_player_send_money_transfer(u64 target_netid, u32 amount);

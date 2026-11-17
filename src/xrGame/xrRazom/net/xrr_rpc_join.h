#pragma once
#include "xrr_net_rpc.h"
#include "xrr_dispatch_ctx.h"

struct lua_State;
struct XrrReader;
struct PeerInventoryItem;
class  XrrNetManager;

// World entry and the level-transition handshake: the join bulk's inbound half,
// the peer's character select, the TRANSITION_PENDING notice pair and the host's
// mid-game difficulty re-push.

// False = the message is not ours.
bool xrr_dispatch_join_msg(lua_State* L, XrrMsgType type, XrrReader& rd,
                           HSteamNetConnection sender);
bool xrr_dispatch_join_up  (XrrMsgType type, XrrUp& c);
bool xrr_dispatch_join_down(XrrMsgType type, XrrDown& c);

// True only inside the info-portion receive handler's local apply, so a wire
// info can be told from a locally originated one.
bool xrr_applying_remote_info_portion();

// items carry only section + count; the host builds the authoritative PeerPlayerData.
void xrr_join_send_character_select(XrrNetManager* mgr, pcstr faction, u32 money,
                                    const xr_vector<PeerInventoryItem>& items);

// originator = Invalid means locally accepted: the host fans out to every peer.
void xrr_join_notify_transition_pending(XrrNetManager* mgr,
    HSteamNetConnection originator = k_HSteamNetConnection_Invalid);

// Host only: retracts an announced transition that was then refused.
void xrr_join_notify_transition_cancel(XrrNetManager* mgr);

// Host-only re-send of the JOIN_DIFFICULTY blob to every ready peer.
void xrr_join_resync_difficulty(XrrNetManager* mgr);

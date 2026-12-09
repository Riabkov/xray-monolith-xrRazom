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

// Sub-action byte for TRANSITION_PENDING.
enum XrrTransitionNotice : u8
{
    XRR_TRANSITION_NOTICE_PENDING = 0x00,  // a transition was accepted: fade + lock input
    XRR_TRANSITION_NOTICE_CANCEL  = 0x01,  // host refused it after announcing: release the fade
};

// False = the message is not ours.
bool xrr_dispatch_join_up  (XrrMsgType type, XrrUp& up);
bool xrr_dispatch_join_down(XrrMsgType type, XrrDown& down);

// True only inside the info-portion receive handler's local apply, so a wire
// info can be told from a locally originated one.
bool xrr_applying_remote_info_portion();

// items carry only section + count; the host builds the authoritative PeerPlayerData.
void xrr_join_send_character_select(XrrPeer& peer, pcstr faction, u32 money,
                                    const xr_vector<PeerInventoryItem>& items);

// originator = Invalid means locally accepted: the host fans out to every peer.
void xrr_join_notify_transition_pending(
    HSteamNetConnection originator = k_HSteamNetConnection_Invalid);

// Retracts an announced transition that was then refused.
void xrr_join_notify_transition_cancel(XrrHost& host);

// WORLD_START to one peer: the host's world has started, so the peer's held load screen goes,
// straight away or, with peer_prompt, at the peer's own "Press Any Key".
void xrr_join_send_world_start(XrrHost& host, u64 netid, bool peer_prompt);

// Host-only re-send of the JOIN_DIFFICULTY blob to every ready peer.
void xrr_join_resync_difficulty();

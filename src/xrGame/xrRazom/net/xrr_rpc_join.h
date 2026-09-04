#pragma once
#include "xrr_net_rpc.h"   // XrrMsgType

struct lua_State;
struct XrrReader;
struct PeerInventoryItem;
class  XrrNetManager;

// World entry and the level-transition handshake: the join bulk's inbound half,
// the peer's character select, the TRANSITION_PENDING notice pair and the host's
// mid-game difficulty re-push. Readers live in xrr_rpc_join.cpp.
//
// The info-portion deltas are the domain's fourth channel and appear nowhere
// here: after their move both senders are reached only from that TU — once from
// the host's re-broadcast, once from the engine bridge — so they are statics.

// Inbound dispatch for this domain's rows; false = the message is not ours.
bool xrr_dispatch_join_msg(lua_State* L, XrrMsgType type, XrrReader& rd,
                           HSteamNetConnection sender);

// True only inside the info-portion receive handler's local apply. Lets
// actor_on_info_callback tell a locally-ORIGINATED info from a wire one, and
// stops the engine hook the apply fires from sending straight back out.
bool xrr_applying_remote_info_portion();

// PEER_CHARACTER_SELECT — peer -> host, faction/loadout from the new-game menu.
// items carry only section + count; the host builds the authoritative
// PeerPlayerData.
void xrr_join_send_character_select(XrrNetManager* mgr, pcstr faction, u32 money,
                                    const xr_vector<PeerInventoryItem>& items);

// TRANSITION_PENDING accept-time notice: host fans to every peer except
// `originator` (Invalid = locally accepted -> all peers); a peer sends up to the
// host, which relays and fades itself. Receivers run Lua OnTransitionPending
// (fade + input lock).
void xrr_join_notify_transition_pending(XrrNetManager* mgr,
    HSteamNetConnection originator = k_HSteamNetConnection_Invalid);

// Retraction of the above: a transition that was announced and then refused.
// Host -> every peer; a peer never sends one, so it is never relayed on.
void xrr_join_notify_transition_cancel(XrrNetManager* mgr);

// Host mid-game difficulty re-push: re-sends the JOIN_DIFFICULTY blob to every
// ready peer, through the same XrrJoinSync::difficulty the join bulk uses.
// Lua-callable (XrrNet():ResyncDifficulty(), debounced in xrr_patch_difficulty).
// No-op on peer / solo / no lua state.
void xrr_join_resync_difficulty(XrrNetManager* mgr);

#pragma once
// PLAYER_NAME_CHANGE (mid-session player rename) — host-validated, atomic across
// the three surfaces that ride the nickname: identity (XrrPeerDb key), routing
// (XrrPlayerManager::PeerInfo) and display (live CInventoryOwner + CSE).
// See docs/plans/xrr_player_rename.md and the enum comment in xrr_net_rpc.h.

#include <steam/steamnetworkingtypes.h>

struct lua_State;
struct XrrReader;

// Entry point for a rename — the xrr_player_name console-var applier is the only caller.
// Host: validates, applies locally and broadcasts NOTIFY (the result fires OnNameChanged /
// OnNameRejected synchronously). Peer: sends REQUEST to the host; the result arrives as
// NOTIFY / REJECT. No-op off a session — the applier assigns the name directly there.
void xrr_request_name_change(pcstr new_name);

// Inbound dispatch for all three PLAYER_NAME_CHANGE sub-actions.
void xrr_handle_player_name_change(lua_State* L, XrrReader& rd, HSteamNetConnection sender);

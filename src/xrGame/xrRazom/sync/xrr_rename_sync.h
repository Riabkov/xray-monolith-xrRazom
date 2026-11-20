#pragma once
// PLAYER_NAME_CHANGE: a host-validated mid-session rename, applied atomically to
// identity (XrrPeerDb key), routing (PeerInfo) and display (CInventoryOwner + CSE).

#include <steam/steamnetworkingtypes.h>

struct XrrUp;
struct XrrDown;

// Called by the xrr_player_name applier; no-op off a session. The host applies at
// once and fires the Lua result synchronously; a peer's REQUEST gets NOTIFY/REJECT.
void xrr_request_name_change(pcstr new_name);

// Host: REQUEST. Peer: NOTIFY and REJECT.
void xrr_handle_player_name_change(XrrUp& up);
void xrr_handle_player_name_change(XrrDown& down);

// The one canonical form of a player name, at every source and on the host's
// checks; empty when nothing printable is left.
xr_string xrr_sanitize_player_name(pcstr raw);

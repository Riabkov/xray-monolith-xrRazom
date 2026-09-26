#pragma once
// PLAYER_NAME_CHANGE: a host-validated mid-session rename, applied atomically to
// identity (XrrPeerDb key), routing (PeerInfo) and display (CInventoryOwner + CSE).

#include <steam/steamnetworkingtypes.h>

struct lua_State;
struct XrrReader;

// Called by the xrr_player_name applier; no-op off a session. The host applies at
// once and fires the Lua result synchronously; a peer's REQUEST gets NOTIFY/REJECT.
void xrr_request_name_change(pcstr new_name);

void xrr_handle_player_name_change(lua_State* L, XrrReader& rd, HSteamNetConnection sender);

#pragma once
#include <steam/steamnetworkingtypes.h>

struct lua_State;
class  XrrNetManager;
class  XrrReader;

// WORLD_MDATA: mirrors host world-m_data keys to peers, which never save and so
// read an empty table. Host-authoritative — a peer-local write re-converges on
// the next rotation. The manifest in xrr_world_mdata.script bounds the channel.

// Host: checks one key per 5 s, in rotation.
void xrr_world_mdata_tick(XrrNetManager* mgr, lua_State* L);

// Host: sends one manifest key now if it changed, instead of waiting for its
// rotation turn. An unlisted key is refused.
void xrr_world_mdata_touch(pcstr key);

void xrr_world_mdata_send_join(HSteamNetConnection conn, lua_State* L);

// Peer: assigns one key into the live m_data.
void xrr_world_mdata_handle(XrrReader& rd, lua_State* L);

void xrr_world_mdata_reset();

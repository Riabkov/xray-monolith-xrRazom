#pragma once
#include "../core/xrr_roles.h"
#include "../core/xrr_buf.h"
#include <steam/steamnetworkingtypes.h>

struct lua_State;
class XrrNetManager;

// An inbound message on the host from a connection with a player record; sender is its netid, never 0.
struct XrrUp
{
    XrrHost&             host;
    u64                  sender;
    HSteamNetConnection  conn;
    XrrReader&           rd;
    const xr_vector<u8>& raw;
    lua_State*           L;
};

// An inbound message on a peer whose link to its host was up when it was dispatched.
struct XrrDown
{
    XrrPeer&             peer;
    HSteamNetConnection  conn;
    XrrReader&           rd;
    const xr_vector<u8>& raw;
    lua_State*           L;
};

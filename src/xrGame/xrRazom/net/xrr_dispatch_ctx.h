#pragma once
#include "../core/xrr_roles.h"
#include "../core/xrr_buf.h"
#include <steam/steamnetworkingtypes.h>

struct lua_State;
class XrrNetManager;

// An inbound message on the host. sender is netid_by_conn(conn), resolved once; 0 = no player record.
struct XrrUp
{
    XrrHost&             host;
    u64                  sender;
    HSteamNetConnection  conn;
    XrrReader&           rd;
    const xr_vector<u8>& raw;
    lua_State*           L;
};

// An inbound message while not hosting; a live link to a host is not implied.
struct XrrDown
{
    XrrNetManager&       net;
    HSteamNetConnection  conn;
    XrrReader&           rd;
    const xr_vector<u8>& raw;
    lua_State*           L;
};

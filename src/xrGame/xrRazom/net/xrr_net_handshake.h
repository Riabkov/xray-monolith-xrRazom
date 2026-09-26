#pragma once
#include "xrr_transport.h"

struct lua_State;
class XrrNetManager;

void xrr_send_hello(HSteamNetConnection conn, u64 snetid, pcstr nickname);

// Also warms the lazy fingerprint caches; call on the main thread before the
// poll thread exists, after pSettings is loaded.
void xrr_handshake_log_identity();

// Must be consumed at receive time, never through the queued dispatch that
// end_session flushes: it arrives right before the host closes the connection.
void xrr_on_mods_diff_received(const xr_vector<u8>& raw);

void xrr_on_hello_received(lua_State* L, HSteamNetConnection conn,
                            const xr_vector<u8>& raw,
                            XrrNetManager& mgr);

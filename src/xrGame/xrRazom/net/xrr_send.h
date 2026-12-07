#pragma once
#include "xrr_net_rpc.h"
#include "../core/xrr_roles.h"

// The sends. The role picks the direction: a peer sends up to the host, the host
// fans out to the row's reach column. A reliable send to one recipient returns whether
// it took the message, the peer overload false also with no link; a fan-out returns true
// with no recipient or when any recipient took it.

bool xrr_send(XrrPeer& peer, XrrMsgType type, const xr_vector<u8>& payload);
void xrr_send_unreliable(XrrPeer& peer, XrrMsgType type, const xr_vector<u8>& payload);

// A WORLD row closes a world-subscribed, not-ready peer whose send failed: its
// row-built world has nothing that would repair the lost delta.
bool xrr_send(XrrHost& host, XrrMsgType type, const xr_vector<u8>& payload);
bool xrr_send_except(XrrHost& host, HSteamNetConnection exclude, XrrMsgType type,
                     const xr_vector<u8>& payload);
void xrr_send_unreliable(XrrHost& host, XrrMsgType type, const xr_vector<u8>& payload);
// Only for a site that narrows the row's reach per call.
bool xrr_send_reach(XrrHost& host, XrrReach reach, XrrMsgType type, const xr_vector<u8>& payload,
                    HSteamNetConnection exclude = k_HSteamNetConnection_Invalid);
// One conn of a World fan-out, for a caller that varies the payload per peer.
bool xrr_send_world_to_conn(XrrHost& host, HSteamNetConnection conn, XrrMsgType type,
                            const xr_vector<u8>& payload);
bool xrr_send_to(XrrHost& host, u64 netid, XrrMsgType type, const xr_vector<u8>& payload);

// Role-free: the join bulk and the rows cut hold only a connection.
bool xrr_send_to_conn(HSteamNetConnection conn, XrrMsgType type, const xr_vector<u8>& payload);
// no_nagle: send now instead of waiting to coalesce with later messages.
void xrr_send_to_conn_unreliable(HSteamNetConnection conn, XrrMsgType type,
                                 const xr_vector<u8>& payload, bool no_nagle = false);

// Hosting: fans out to the row's reach except the originator. As a peer: up.
bool xrr_send_any(XrrMsgType type, const xr_vector<u8>& payload,
                  HSteamNetConnection originator = k_HSteamNetConnection_Invalid);

// Forward an already-framed packet (type byte at [0]) uncounted, to its row's reach:
// it was counted on its way in. A WORLD row closes a not-ready peer whose reliable
// relay failed.
void xrr_relay(XrrHost& host, HSteamNetConnection exclude, const xr_vector<u8>& raw_packet);
void xrr_relay_unreliable(XrrHost& host, HSteamNetConnection exclude, const xr_vector<u8>& raw_packet);
// To one listener the caller picked, sent now rather than held to coalesce.
void xrr_relay_unreliable_to(HSteamNetConnection conn, const xr_vector<u8>& raw_packet);

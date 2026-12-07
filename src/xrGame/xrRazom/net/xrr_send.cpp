#include "stdafx.h"
#include "xrr_send.h"
#include "xrr_net_manager.h"

static bool refuse_unreached(XrrMsgType type)
{
    static bool s_logged[256] = {};
    const u8 type_byte = static_cast<u8>(type);
    if (!s_logged[type_byte])
    {
        s_logged[type_byte] = true;
        Msg("![xrRazom][RPC] fan-out of msg 0x%02X, whose row declares no reach — not sent",
            (u32)type_byte);
    }
    return false;
}

static bool fan_out(XrrHost& host, XrrReach reach, HSteamNetConnection exclude, XrrMsgType type,
                    const xr_vector<u8>& payload)
{
    if (reach == XrrReach::None) return refuse_unreached(type);
    if (reach == XrrReach::World)
    {
        const xr_vector<HSteamNetConnection>& conns = host.net.ready_conns(exclude, XrrReach::World);
        bool any_ok = conns.empty();
        for (HSteamNetConnection conn : conns)
            if (xrr_send_world_to_conn(host, conn, type, payload))
                any_ok = true;
        return any_ok;
    }
    return XrrRpcDispatcher::broadcast_reliable(host.net.ready_conns(exclude, reach), type, payload);
}

bool xrr_send(XrrPeer& peer, XrrMsgType type, const xr_vector<u8>& payload)
{
    return peer.net.link().send_to_host(true, type, payload);
}

void xrr_send_unreliable(XrrPeer& peer, XrrMsgType type, const xr_vector<u8>& payload)
{
    peer.net.link().send_to_host(false, type, payload);
}

bool xrr_send(XrrHost& host, XrrMsgType type, const xr_vector<u8>& payload)
{
    return fan_out(host, xrr_msg_reach(type), k_HSteamNetConnection_Invalid, type, payload);
}

bool xrr_send_except(XrrHost& host, HSteamNetConnection exclude, XrrMsgType type,
                     const xr_vector<u8>& payload)
{
    return fan_out(host, xrr_msg_reach(type), exclude, type, payload);
}

void xrr_send_unreliable(XrrHost& host, XrrMsgType type, const xr_vector<u8>& payload)
{
    const XrrReach reach = xrr_msg_reach(type);
    if (reach == XrrReach::None)
    {
        refuse_unreached(type);
        return;
    }
    XrrRpcDispatcher::broadcast_unreliable(host.net.ready_conns(k_HSteamNetConnection_Invalid, reach),
                                           type, payload);
}

bool xrr_send_reach(XrrHost& host, XrrReach reach, XrrMsgType type, const xr_vector<u8>& payload,
                    HSteamNetConnection exclude)
{
    return fan_out(host, reach, exclude, type, payload);
}

bool xrr_send_world_to_conn(XrrHost& host, HSteamNetConnection conn, XrrMsgType type,
                            const xr_vector<u8>& payload)
{
    if (XrrRpcDispatcher::send_reliable(conn, type, payload)) return true;

    XrrPlayerManager& players = *host.net.get_player_manager();
    const u64 netid = players.netid_by_conn(conn);
    if (conn == k_HSteamNetConnection_Invalid || !netid || players.is_ready(netid)
        || !players.is_world_reachable(netid))
        return false;

    if (host.net.close_peer_conn(conn, "ui_xrr_session_lost_during_load"))
        Msg("![xrRazom][world] msg 0x%02X to world-subscribed peer %llu FAILED — closing the connection",
            (u32)static_cast<u8>(type), netid);
    players.clear_world(netid);
    return false;
}

bool xrr_send_to(XrrHost& host, u64 netid, XrrMsgType type, const xr_vector<u8>& payload)
{
    const HSteamNetConnection conn = host.net.get_player_manager()->conn_by_netid(netid);
    if (conn != k_HSteamNetConnection_Invalid)
        return XrrRpcDispatcher::send_reliable(conn, type, payload);
    Msg("![xrRazom] xrr_send_to: no connected peer %llu — msg 0x%02X dropped (%u bytes)",
        netid, (u32)static_cast<u8>(type), (u32)payload.size());
    return false;
}

bool xrr_send_to_conn(HSteamNetConnection conn, XrrMsgType type, const xr_vector<u8>& payload)
{
    return XrrRpcDispatcher::send_reliable(conn, type, payload);
}

void xrr_send_to_conn_unreliable(HSteamNetConnection conn, XrrMsgType type,
                                 const xr_vector<u8>& payload, bool no_nagle)
{
    XrrRpcDispatcher::send_unreliable(conn, type, payload, no_nagle);
}

bool xrr_send_any(XrrMsgType type, const xr_vector<u8>& payload, HSteamNetConnection originator)
{
    if (XrrHost* host = xrr_host()) return xrr_send_except(*host, originator, type, payload);
    if (XrrPeer* peer = xrr_peer()) return xrr_send(*peer, type, payload);
    return false;
}

static bool relay_reach(const xr_vector<u8>& raw_packet, XrrReach& reach)
{
    if (raw_packet.empty()) return false;
    const XrrMsgType type = static_cast<XrrMsgType>(raw_packet[0]);
    reach = xrr_msg_reach(type);
    if (reach != XrrReach::None) return true;
    refuse_unreached(type);
    return false;
}

void xrr_relay(XrrHost& host, HSteamNetConnection exclude, const xr_vector<u8>& raw_packet)
{
    XrrReach reach;
    if (!relay_reach(raw_packet, reach)) return;
    XrrPlayerManager& players = *host.net.get_player_manager();
    for (HSteamNetConnection conn : host.net.ready_conns(exclude, reach))
    {
        const EResult res = host.net.link().send_raw(conn, raw_packet, /*reliable*/ true);
        if (res == k_EResultOK) continue;
        Msg("![xrRazom][RPC] RELIABLE RELAY FAILED type=0x%02X (%u bytes) res=%d — peer will desync",
            (u32)raw_packet[0], (u32)raw_packet.size(), (int)res);
        xrr_reliable_send_refused(conn, raw_packet[0], res);
        const u64 netid = players.netid_by_conn(conn);
        if (reach == XrrReach::World && netid && !players.is_ready(netid))
        {
            host.net.close_peer_conn(conn, "ui_xrr_session_lost_during_load");
            players.clear_world(netid);
        }
    }
}

void xrr_relay_unreliable(XrrHost& host, HSteamNetConnection exclude, const xr_vector<u8>& raw_packet)
{
    XrrReach reach;
    if (!relay_reach(raw_packet, reach)) return;
    for (HSteamNetConnection conn : host.net.ready_conns(exclude, reach))
        host.net.link().send_raw(conn, raw_packet, /*reliable*/ false);
}

void xrr_relay_unreliable_to(HSteamNetConnection conn, const xr_vector<u8>& raw_packet)
{
    // Not send_raw: it has no NoNagle form.
    SteamNetworkingSockets()->SendMessageToConnection(
        conn, raw_packet.data(), static_cast<u32>(raw_packet.size()),
        k_nSteamNetworkingSend_UnreliableNoNagle, nullptr);
}

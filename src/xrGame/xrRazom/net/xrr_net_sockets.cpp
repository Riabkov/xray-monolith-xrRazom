#include "stdafx.h"
#include "xrr_net_sockets.h"
#include "xrr_transport.h"

// A reliable send that does not fit the GNS send buffer (512 KB default) is
// dropped, not queued, and the join flow bursts several hundred KB in one tick.
static constexpr int32 XRR_NET_SEND_BUFFER_BYTES = 4 * 1024 * 1024;

bool XrrServer::open_listen_socket(u16 virtual_port,
                                   PFN_SteamNetConnectionStatusChanged callback)
{
    SteamNetworkingConfigValue_t opts[2];
    int n = 0;
    if (callback)
        opts[n++].SetPtr(k_ESteamNetworkingConfig_Callback_ConnectionStatusChanged,
                         reinterpret_cast<void*>(callback));
    opts[n++].SetInt32(k_ESteamNetworkingConfig_SendBufferSize, XRR_NET_SEND_BUFFER_BYTES);

    m_socket = SteamNetworkingSockets()->CreateListenSocketP2P(virtual_port, n, opts);
    return m_socket != k_HSteamListenSocket_Invalid;
}

bool XrrServer::is_socket_open() const
{
    return m_socket != k_HSteamListenSocket_Invalid;
}

void XrrServer::close_listen_socket()
{
    if (m_socket != k_HSteamListenSocket_Invalid)
    {
        SteamNetworkingSockets()->CloseListenSocket(m_socket);
        m_socket = k_HSteamListenSocket_Invalid;
    }
}

bool XrrServer::open_listen_socket_ip(u16 port,
                                       PFN_SteamNetConnectionStatusChanged /*callback*/)
{
    SteamNetworkingIPAddr localAddr;
    localAddr.Clear();
    localAddr.m_port = port;

    SteamNetworkingConfigValue_t opts[2];
    opts[0].SetInt32(k_ESteamNetworkingConfig_IP_AllowWithoutAuth, 2);
    opts[1].SetInt32(k_ESteamNetworkingConfig_SendBufferSize, XRR_NET_SEND_BUFFER_BYTES);

    m_socket = SteamNetworkingSockets()->CreateListenSocketIP(localAddr, 2, opts);
    return m_socket != k_HSteamListenSocket_Invalid;
}

// SteamNetworkingIPAddr::ParseString is not inlined in the Steamworks SDK and
// has no import lib entry.
static bool parse_ip_addr(pcstr addr_port, SteamNetworkingIPAddr& out)
{
    out.Clear();
    char  ip_str[64] = {};
    int   port = 0;
    sscanf(addr_port, "%63[^:]:%d", ip_str, &port);
    if (port <= 0 || port > 65535) return false;

    unsigned a, b, c, d;
    if (sscanf(ip_str, "%u.%u.%u.%u", &a, &b, &c, &d) != 4) return false;
    if (a > 255 || b > 255 || c > 255 || d > 255)             return false;

    // IPv4-mapped IPv6: ::ffff:a.b.c.d
    out.m_ipv6[10] = 0xFF;
    out.m_ipv6[11] = 0xFF;
    out.m_ipv6[12] = static_cast<uint8>(a);
    out.m_ipv6[13] = static_cast<uint8>(b);
    out.m_ipv6[14] = static_cast<uint8>(c);
    out.m_ipv6[15] = static_cast<uint8>(d);
    out.m_port     = static_cast<uint16>(port);
    return true;
}

bool XrrClient::connect(const SteamNetworkingIdentity& host_identity, u16 virtual_port,
                        PFN_SteamNetConnectionStatusChanged callback)
{
    SteamNetworkingConfigValue_t opts[2];
    int n = 0;
    if (callback)
        opts[n++].SetPtr(k_ESteamNetworkingConfig_Callback_ConnectionStatusChanged,
                         reinterpret_cast<void*>(callback));
    opts[n++].SetInt32(k_ESteamNetworkingConfig_SendBufferSize, XRR_NET_SEND_BUFFER_BYTES);

    m_connection = SteamNetworkingSockets()->ConnectP2P(host_identity, virtual_port, n, opts);
    return m_connection != k_HSteamNetConnection_Invalid;
}

bool XrrClient::connect_ip(pcstr addr_port,
                            PFN_SteamNetConnectionStatusChanged /*callback*/)
{
    SteamNetworkingIPAddr addr;
    if (!parse_ip_addr(addr_port, addr))
        return false;

    SteamNetworkingConfigValue_t opts[2];
    opts[0].SetInt32(k_ESteamNetworkingConfig_IP_AllowWithoutAuth, 2);
    opts[1].SetInt32(k_ESteamNetworkingConfig_SendBufferSize, XRR_NET_SEND_BUFFER_BYTES);

    m_connection = SteamNetworkingSockets()->ConnectByIPAddress(addr, 2, opts);
    return m_connection != k_HSteamNetConnection_Invalid;
}

bool XrrClient::is_connected() const
{
    return m_connection != k_HSteamNetConnection_Invalid;
}

void XrrClient::disconnect(bool linger)
{
    if (m_connection != k_HSteamNetConnection_Invalid)
    {
        HSteamNetConnection c = m_connection;
        m_connection = k_HSteamNetConnection_Invalid;
        SteamNetworkingSockets()->CloseConnection(c, 0, linger ? "session_end" : nullptr, linger);
    }
}

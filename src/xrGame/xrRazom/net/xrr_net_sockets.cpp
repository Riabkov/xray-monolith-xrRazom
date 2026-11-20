#include "stdafx.h"
#include "xrr_net_sockets.h"
#include "xrr_transport.h"

static constexpr int XRR_NET_SEND_OPTS = 3;

// Accepted connections inherit a listen socket's options.
static int add_send_opts(SteamNetworkingConfigValue_t* opts, int count)
{
    opts[count++].SetInt32(k_ESteamNetworkingConfig_SendBufferSize, XRR_NET_SEND_BUFFER_BYTES);
    opts[count++].SetInt32(k_ESteamNetworkingConfig_SendRateMin, XRR_NET_SEND_RATE_MIN);
    opts[count++].SetInt32(k_ESteamNetworkingConfig_SendRateMax, XRR_NET_SEND_RATE_MAX);
    return count;
}

bool XrrServer::open_listen_socket(u16 virtual_port,
                                   PFN_SteamNetConnectionStatusChanged callback)
{
    SteamNetworkingConfigValue_t opts[1 + XRR_NET_SEND_OPTS];
    int count = 0;
    if (callback)
        opts[count++].SetPtr(k_ESteamNetworkingConfig_Callback_ConnectionStatusChanged,
                         reinterpret_cast<void*>(callback));
    count = add_send_opts(opts, count);

    m_socket = SteamNetworkingSockets()->CreateListenSocketP2P(virtual_port, count, opts);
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

    SteamNetworkingConfigValue_t opts[1 + XRR_NET_SEND_OPTS];
    opts[0].SetInt32(k_ESteamNetworkingConfig_IP_AllowWithoutAuth, 2);
    const int count = add_send_opts(opts, 1);

    m_socket = SteamNetworkingSockets()->CreateListenSocketIP(localAddr, count, opts);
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

    unsigned octet1, octet2, octet3, octet4;
    if (sscanf(ip_str, "%u.%u.%u.%u", &octet1, &octet2, &octet3, &octet4) != 4) return false;
    if (octet1 > 255 || octet2 > 255 || octet3 > 255 || octet4 > 255)             return false;

    // IPv4-mapped IPv6: ::ffff:a.b.c.d
    out.m_ipv6[10] = 0xFF;
    out.m_ipv6[11] = 0xFF;
    out.m_ipv6[12] = static_cast<uint8>(octet1);
    out.m_ipv6[13] = static_cast<uint8>(octet2);
    out.m_ipv6[14] = static_cast<uint8>(octet3);
    out.m_ipv6[15] = static_cast<uint8>(octet4);
    out.m_port     = static_cast<uint16>(port);
    return true;
}

bool XrrClient::connect(const SteamNetworkingIdentity& host_identity, u16 virtual_port,
                        PFN_SteamNetConnectionStatusChanged callback)
{
    SteamNetworkingConfigValue_t opts[1 + XRR_NET_SEND_OPTS];
    int count = 0;
    if (callback)
        opts[count++].SetPtr(k_ESteamNetworkingConfig_Callback_ConnectionStatusChanged,
                         reinterpret_cast<void*>(callback));
    count = add_send_opts(opts, count);

    m_connection = SteamNetworkingSockets()->ConnectP2P(host_identity, virtual_port, count, opts);
    return m_connection != k_HSteamNetConnection_Invalid;
}

bool XrrClient::connect_ip(pcstr addr_port,
                            PFN_SteamNetConnectionStatusChanged /*callback*/)
{
    SteamNetworkingIPAddr addr;
    if (!parse_ip_addr(addr_port, addr))
        return false;

    SteamNetworkingConfigValue_t opts[1 + XRR_NET_SEND_OPTS];
    opts[0].SetInt32(k_ESteamNetworkingConfig_IP_AllowWithoutAuth, 2);
    const int count = add_send_opts(opts, 1);

    m_connection = SteamNetworkingSockets()->ConnectByIPAddress(addr, count, opts);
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
        HSteamNetConnection conn = m_connection;
        m_connection = k_HSteamNetConnection_Invalid;
        SteamNetworkingSockets()->CloseConnection(conn, 0, linger ? "session_end" : nullptr, linger);
    }
}

#pragma once
#include <atomic>
#include "xrr_transport.h"

// A reliable send that does not fit the GNS send buffer (512 KB default) is
// dropped, not queued. A cap, not an allocation: it must hold a whole world cut.
static constexpr int32 XRR_NET_SEND_BUFFER_BYTES = 16 * 1024 * 1024;

// The Steam runtime otherwise pins min = max at 256 KiB/s, ~7.6 s for one world cut.
static constexpr int32 XRR_NET_SEND_RATE_MIN = 256 * 1024;
static constexpr int32 XRR_NET_SEND_RATE_MAX = 4 * 1024 * 1024;

class XrrServer
{
public:
    XrrServer()  = default;
    ~XrrServer() { close_listen_socket(); }

    bool open_listen_socket(u16 virtual_port = 0,
                            PFN_SteamNetConnectionStatusChanged callback = nullptr);
    bool open_listen_socket_ip(u16 port,
                               PFN_SteamNetConnectionStatusChanged callback = nullptr);

    bool is_socket_open()    const;
    void close_listen_socket();

    HSteamListenSocket socket() const { return m_socket; }

private:
    HSteamListenSocket m_socket{ k_HSteamListenSocket_Invalid };
};


class XrrClient
{
public:
    XrrClient()  = default;
    ~XrrClient() { disconnect(); }

    bool connect(const SteamNetworkingIdentity& host_identity, u16 virtual_port = 0,
                 PFN_SteamNetConnectionStatusChanged callback = nullptr);
    bool connect_ip(pcstr addr_port,
                    PFN_SteamNetConnectionStatusChanged callback = nullptr);

    bool is_connected() const;
    // linger flushes queued reliable data before closing; a clean leave needs it,
    // or everything end_session sent is discarded.
    void disconnect(bool linger = false);

    HSteamNetConnection connection() const { return m_connection.load(std::memory_order_relaxed); }
    // True for the one caller that swaps `conn` out: the loss hand-off's single writer.
    bool release(HSteamNetConnection conn) { return m_connection.compare_exchange_strong(conn, k_HSteamNetConnection_Invalid); }
    // Takes over a connection another client opened (XrrLink::adopt_trial).
    void adopt(HSteamNetConnection conn) { m_connection.store(conn); }

private:
    std::atomic<HSteamNetConnection> m_connection{ k_HSteamNetConnection_Invalid };
};

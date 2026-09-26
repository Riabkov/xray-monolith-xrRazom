#pragma once
#include <atomic>
#include "xrr_transport.h"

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

    void assign_socket(HSteamListenSocket s) { m_socket = s; }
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
    void assign_connection(HSteamNetConnection c) { m_connection.store(c, std::memory_order_relaxed); }

private:
    std::atomic<HSteamNetConnection> m_connection{ k_HSteamNetConnection_Invalid };
};

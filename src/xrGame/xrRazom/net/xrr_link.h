#pragma once
#include "xrr_net_sockets.h"
#include "xrr_net_rpc.h"
#include <atomic>
#include <mutex>
#include <thread>

// The GNS link: sockets, the background poll thread, and the queues that hand
// its work to the main thread. Everything the poll thread and the GNS / Steam
// callbacks reach is a member here.
class XrrLink
{
public:
    XrrLink();
    ~XrrLink();

    // Idempotent; safe at engine start.
    static void init_gns();

    // Identity
    // SteamID when Steam is up and the session is not LAN, else the persistent LAN
    // id. Also called from the poll thread.
    u64  self_id() const;
    u64  lan_id() const { return m_lan_id; }
    bool is_lan()  const { return m_is_lan; }

    // Snapshot for the poll thread's HELLO: the source xr_string must never cross threads.
    void set_hello_nickname(pcstr name);

    // Session establishment (main thread)
    void open_listen_steam(u16 virtual_port);
    void open_listen_lan(u16 port);

    bool connect_steam(u64 host_steam64, u16 virtual_port);
    bool connect_lan(pcstr addr_port);

    void close_session(bool hosting, const xr_vector<HSteamNetConnection>& peer_conns);

    bool is_listening()      const { return m_server.is_socket_open(); }
    bool is_peer_connected() const { return m_client.is_connected(); }
    HSteamNetConnection host_conn() const { return m_client.connection(); }

    // Main-thread drains
    void drain_accepts(bool hosting);

    // Raw conn handles of dropped peers; the caller resolves conn→netid.
    void take_disconnects(xr_vector<u32>& out);

    // 0 when no "+connect <id>" is pending.
    u64  take_steam_join();

    bool take_client_connected();

    // out_reason = GNS's end-debug string.
    bool take_session_lost(xr_string& out_reason);

    // A parked remote-closed connection still counts as an open session.
    bool has_parked_lost_conn() const;

    // The host flushes the mods-diff report right before closing, so it can still
    // sit in the dead connection's queue. Hands out framed packets (type byte at [0]).
    void drain_lost_connection(xr_vector<xr_vector<u8>>& out);

    void clear_handoff();

    // The caller Release()s each message.
    int receive_host(SteamNetworkingMessage_t** out, int max);
    int receive_peer(SteamNetworkingMessage_t** out, int max);

    // Send
    void send_to_host(bool reliable, XrrMsgType type, const xr_vector<u8>& payload);

    // Already-framed packet (type byte at [0]). Bypasses the dispatcher: a relayed
    // packet was already counted on its way in.
    EResult send_raw(HSteamNetConnection conn, const xr_vector<u8>& packet, bool reliable);

    void set_pending_join_steam64(u64 id) { m_pending_join_steam64.store(id, std::memory_order_relaxed); }

private:
    static void s_on_connection_changed(SteamNetConnectionStatusChangedCallback_t* info);
    void        on_connection_changed(SteamNetConnectionStatusChangedCallback_t* info);
    void        poll_loop();

    XrrServer          m_server;
    XrrClient          m_client;
    HSteamNetPollGroup m_poll_group{ k_HSteamNetPollGroup_Invalid };

    u64  m_lan_id{ 0 };
    // Read by the poll thread through self_id() without the mutex. Forces the LAN
    // id even when Steam is up (same-machine testing).
    std::atomic<bool> m_is_lan{ false };
    char m_nickname_hello[64]{};

    // Guards the handoff queues and m_nickname_hello.
    std::mutex     m_handoff_mutex;
    xr_vector<u32> m_pending_disconnects;
    xr_vector<u32> m_pending_accepts;

    std::atomic<bool> m_pending_client_connected{ false };
    std::atomic<bool> m_pending_session_lost{ false };
    char              m_pending_close_reason[128]{};    // written before m_pending_session_lost store
    std::atomic<u32>  m_pending_lost_conn{ k_HSteamNetConnection_Invalid };
    std::atomic<u64>  m_pending_join_steam64{ 0 };

    // HELLO goes out from poll_loop, outside the GNS callback.
    std::atomic<u32>  m_pending_hello_conn{ k_HSteamNetConnection_Invalid };

    // Runs RunCallbacks() so GNS delivers state changes with no level loaded.
    std::thread       m_poll_thread;
    std::atomic<bool> m_poll_running{ false };

    static XrrLink* s_instance;
};

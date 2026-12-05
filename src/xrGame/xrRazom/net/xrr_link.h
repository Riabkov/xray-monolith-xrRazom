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
    bool open_listen_steam(u16 virtual_port);
    bool open_listen_lan(u16 port);

    bool connect_steam(u64 host_steam64, u16 virtual_port);
    bool connect_lan(pcstr addr_port);

    void close_session(bool hosting, const xr_vector<HSteamNetConnection>& peer_conns);

    bool is_listening()      const { return m_server.is_socket_open(); }
    bool is_peer_connected() const { return m_client.is_connected(); }
    HSteamNetConnection host_conn() const { return m_client.connection(); }
    // 0 without a link, or for a LAN host.
    u64  host_steam64() const;

    // Main-thread drains
    void drain_accepts(bool hosting);

    // Raw conn handles of dropped peers; the caller resolves conn→netid.
    void take_disconnects(xr_vector<u32>& out);

    // Host: closes a peer's connection and queues it for take_disconnects, since
    // a local close raises no status callback. False, queuing nothing, for a handle
    // already closed (by us or the poll thread), so a connection is queued once.
    bool close_peer(HSteamNetConnection conn, pcstr reason);

    // 0 when no "+connect <id>" is pending.
    u64  take_steam_join();

    bool take_client_connected();

    // Peer: ends the host link with a lingering close and hands the loss to the main
    // thread as a remote close would, with our own reason. False when there is no link
    // or a remote close won it. Touches only link members: the poll thread's HELLO calls it.
    bool lose_host(pcstr reason);

    // out_reason = GNS's end-debug string, or the reason given to lose_host.
    bool take_session_lost(xr_string& out_reason);

    // A lost link not torn down yet (a parked remote close, or lose_host) still counts
    // as an open session.
    bool has_lost_link() const;

    // The host flushes the mods-diff report right before closing, so it can still
    // sit in the dead connection's queue. Hands out framed packets (type byte at [0]).
    void drain_lost_connection(xr_vector<xr_vector<u8>>& out);

    void clear_handoff();

    // The caller Release()s each message.
    int receive_host(SteamNetworkingMessage_t** out, int max);
    int receive_peer(SteamNetworkingMessage_t** out, int max);

    // Send. False when not connected, or when a reliable send failed.
    bool send_to_host(bool reliable, XrrMsgType type, const xr_vector<u8>& payload);

    // Already-framed packet (type byte at [0]). Bypasses the dispatcher: a relayed
    // packet was already counted on its way in.
    EResult send_raw(HSteamNetConnection conn, const xr_vector<u8>& packet, bool reliable);

    void set_pending_join_steam64(u64 id) { m_pending_join_steam64.store(id, std::memory_order_relaxed); }

    // Join trial: a connection to a host opened from inside a world. It is no session:
    // nothing reads it but the manager's trial service, so every role predicate stays
    // false until adopt_trial makes it the session's link. Its HELLO carries the id the
    // session will have (LAN or Steam), whatever m_is_lan says meanwhile.
    bool start_trial_steam(u64 host_steam64, u16 virtual_port);
    bool start_trial_lan(pcstr addr_port);
    int  receive_trial(SteamNetworkingMessage_t** out, int max);
    // True once the host closed it or the transport gave up: out_reason is GNS's end-debug
    // string, salvaged what still sat in it (a HELLO_MODS_DIFF), type byte at [0].
    bool take_trial_lost(xr_string& out_reason, xr_vector<xr_vector<u8>>& salvaged);
    void close_trial(pcstr reason);
    // The trial's handle moves to m_client and the LAN latch follows it. False when the
    // trial was lost in the hand-off; take_trial_lost then reports it.
    bool adopt_trial();

private:
    static void s_on_connection_changed(SteamNetConnectionStatusChangedCallback_t* info);
    void        on_connection_changed(SteamNetConnectionStatusChangedCallback_t* info);
    void        poll_loop();

    XrrServer          m_server;
    XrrClient          m_client;
    XrrClient          m_trial;
    bool               m_trial_lan{ false };                // main thread only
    std::atomic<u64>   m_trial_self_id{ 0 };                // read by the poll thread's HELLO
    char               m_trial_close_reason[128]{};         // written before m_trial_lost_conn
    std::atomic<u32>   m_trial_lost_conn{ k_HSteamNetConnection_Invalid };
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
    std::atomic<bool> m_host_lost_locally{ false };   // lose_host ran; nothing is parked
    std::atomic<u64>  m_pending_join_steam64{ 0 };

    // HELLO goes out from poll_loop, outside the GNS callback.
    std::atomic<u32>  m_pending_hello_conn{ k_HSteamNetConnection_Invalid };

    // Runs RunCallbacks() so GNS delivers state changes with no level loaded.
    std::thread       m_poll_thread;
    std::atomic<bool> m_poll_running{ false };

    static XrrLink* s_instance;
};

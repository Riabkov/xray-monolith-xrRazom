#pragma once
#include "xrr_net_sockets.h"  // XrrServer / XrrClient — the two GNS handles
#include "xrr_net_rpc.h"      // XrrMsgType (send_to_host)
#include <atomic>
#include <mutex>
#include <thread>

// The GNS link: sockets, the background poll thread, and the queues that hand
// its work to the main thread. Everything the poll thread, the GNS callback and
// the Steam overlay's join callback reach is a member here, so "must not touch
// main-thread state" is a property of the type instead of a rule to remember.
class XrrLink
{
public:
    XrrLink();
    ~XrrLink();

    // Registers the GNS global callbacks and kicks off SDR warm-up.
    // Idempotent — safe to call at engine start.
    static void init_gns();

    // ── Identity ─────────────────────────────────────────────────────────────
    // SteamID when Steam is up and the session isn't LAN-forced; the persistent
    // LAN id otherwise. Read from the poll thread (HELLO) as well as the main one.
    u64  self_id() const;
    u64  lan_id() const { return m_lan_id; }
    bool is_lan()  const { return m_is_lan; }

    // Fixed-buffer snapshot of the nickname for the poll thread's HELLO send.
    // The xr_string it comes from must never cross threads (UAF window on
    // reassignment), so the copy is taken here under the handoff mutex.
    // XrrNetManager's constructor is the first caller; until it runs the
    // snapshot is empty, which no HELLO can observe (one needs a connection,
    // and only the main thread opens those).
    void set_hello_nickname(pcstr name);

    // ── Session establishment (main thread) ──────────────────────────────────
    // The listen sockets log a failed handle rather than report it: by that
    // point the host has committed to the session.
    void open_listen_steam(u16 virtual_port);
    void open_listen_lan(u16 port);

    // The connects report whether a handle exists, because a join that never got
    // one must arm no session state: connect_lan latches the LAN identity only on
    // success, so self_id() keeps reporting the Steam id after a failed join.
    bool connect_steam(u64 host_steam64, u16 virtual_port);
    bool connect_lan(pcstr addr_port);

    // Closes every peer connection (host, peer_conns) or the link to the host
    // (peer), then the listen socket and the poll group.
    void close_session(bool hosting, const xr_vector<HSteamNetConnection>& peer_conns);

    bool is_listening()      const { return m_server.is_socket_open(); }
    bool is_peer_connected() const { return m_client.is_connected(); }
    HSteamNetConnection host_conn() const { return m_client.connection(); }

    // ── Main-thread drains ───────────────────────────────────────────────────
    // Accept the conns the GNS callback queued. Deferred to here because
    // AcceptConnection on a poll group that end_session already destroyed is UB,
    // and `hosting` is main-thread state the callback may not read.
    void drain_accepts(bool hosting);

    // Raw conn handles of peers that dropped. conn→netid needs the player
    // manager, so the callback parks the handle and the caller resolves it.
    void take_disconnects(xr_vector<u32>& out);

    // Steam overlay / cold-start "+connect <id>"; 0 when none is pending.
    u64  take_steam_join();

    // One-shot: our outbound connection reached Connected and HELLO went out.
    bool take_client_connected();

    // One-shot: the host closed on us. out_reason carries GNS's end-debug string.
    bool take_session_lost(xr_string& out_reason);

    // A remote-closed connection is parked for drain_lost_connection — the one
    // thing that still counts as an open session after the handle was dropped.
    bool has_parked_lost_conn() const;

    // The mods-diff report races the close event: the host flushes it right
    // before CloseConnection, so it usually sits undrained in the dead
    // connection's queue when session-lost fires. Hands the remnant to `out` as
    // framed packets (type byte at [0]) for the caller to classify, then frees
    // the half-closed connection GNS still tracks.
    void drain_lost_connection(xr_vector<xr_vector<u8>>& out);

    // end_session: nothing the poll thread queued may reach the next session.
    void clear_handoff();

    // Raw GNS receive — host poll group / the peer's link to the host. Returns
    // the message count; the caller Release()s each. 0 when that side is idle.
    int receive_host(SteamNetworkingMessage_t** out, int max);
    int receive_peer(SteamNetworkingMessage_t** out, int max);

    // ── Send ─────────────────────────────────────────────────────────────────
    // Peer → host. Delegates to XrrRpcDispatcher, so this lane frames, counts
    // and logs exactly like every other send — it is the same code.
    void send_to_host(bool reliable, XrrMsgType type, const xr_vector<u8>& payload);

    // Already-framed packet (type byte at [0]) to one connection — the relay
    // lanes, which forward a peer's packet untouched. This one does bypass the
    // dispatcher: the packet is the peer's, already framed and already counted
    // on its way in, so re-framing it is impossible and re-counting it is wrong.
    EResult send_raw(HSteamNetConnection conn, const xr_vector<u8>& packet, bool reliable);

    // Cold-start "+connect <id>" parse in xrr_steam.cpp, before Lua and the
    // actor binder are up. Drained on the main thread by take_steam_join().
    void set_pending_join_steam64(u64 id) { m_pending_join_steam64.store(id, std::memory_order_relaxed); }

private:
    static void s_on_connection_changed(SteamNetConnectionStatusChangedCallback_t* info);
    void        on_connection_changed(SteamNetConnectionStatusChangedCallback_t* info);
    void        poll_loop();

    XrrServer          m_server;
    XrrClient          m_client;
    HSteamNetPollGroup m_poll_group{ k_HSteamNetPollGroup_Invalid };

    u64  m_lan_id{ 0 };          // random per-instance ID — unique per process, used as peer identity
    // Written by the session start/end paths on the main thread, read by the
    // poll thread through self_id() — the one field here that crosses without
    // the mutex. Forces the LAN id even when Steam is up (same-machine testing).
    std::atomic<bool> m_is_lan{ false };
    char m_nickname_hello[64]{};

    // Guards the poll-thread → main-thread handoff queues + m_nickname_hello.
    // The GNS callback stashes only raw conn handles; conn→netid resolution and
    // all GNS accept/poll-group calls happen on the main thread (drain_*).
    std::mutex     m_handoff_mutex;
    xr_vector<u32> m_pending_disconnects;   // conn handles, resolved by the caller
    xr_vector<u32> m_pending_accepts;       // incoming conns awaiting AcceptConnection (host)

    std::atomic<bool> m_pending_client_connected{ false };
    std::atomic<bool> m_pending_session_lost{ false };  // peer: host closed connection
    char              m_pending_close_reason[128]{};    // written before m_pending_session_lost store
    // Peer: the remote-closed conn handle, kept past assign_connection(Invalid)
    // so drain_lost_connection can pull the messages GNS delivered before the
    // close (the HELLO_MODS_DIFF report races the close event) and then free
    // the half-closed connection properly.
    std::atomic<u32>  m_pending_lost_conn{ k_HSteamNetConnection_Invalid };
    std::atomic<u64>  m_pending_join_steam64{ 0 };

    // Set by the GNS callback, consumed by poll_loop, which sends the HELLO
    // outside the callback context.
    std::atomic<u32>  m_pending_hello_conn{ k_HSteamNetConnection_Invalid };

    // Background poll thread — calls RunCallbacks() so GNS delivers state changes
    // even when no game level is running (e.g. peer at main menu).
    std::thread       m_poll_thread;
    std::atomic<bool> m_poll_running{ false };

    static XrrLink* s_instance;
};

#include "stdafx.h"
#include "xrr_link.h"
#include "xrr_net_handshake.h"      // xrr_send_hello
#include "xrr_transport.h"          // single-point transport (Steam SDK or standalone GNS)
#include <steam/isteamuser.h>
#include <steam/isteamfriends.h>    // GameRichPresenceJoinRequested_t (Steam-mode only)
#include <steam/isteamnetworkingutils.h>
#include <chrono>

XrrLink* XrrLink::s_instance = nullptr;

// ── Transport init ────────────────────────────────────────────────────────────

// Only logs terminal status — SDR warm-up flips through several intermediate
// states (cert fetch / ping-in-progress) that aren't actionable on their own.
static void s_on_sdr_status_changed(SteamRelayNetworkStatus_t* s)
{
    if (!s) return;
    static int s_last_avail = -1;
    if (s->m_eAvail == s_last_avail) return;
    s_last_avail = s->m_eAvail;
    Msg("[xrRazom] SDR avail=%d (%s)", (int)s->m_eAvail, s->m_debugMsg);
}

// Transport is brought up by xrr_steam_init() earlier in engine boot — either
// Steam SDK (full P2P/SDR/Friends) or standalone GameNetworkingSockets (LAN /
// direct-IP only). This routine only registers callbacks on the already-live
// transport and configures Steam-only features when applicable.
void XrrLink::init_gns()
{
    using xrr::transport::Mode;
    if (xrr::transport::mode() == Mode::None)
    {
        Msg("![xrRazom] init_gns skipped — no transport available; co-op networking disabled this run");
        return;
    }

    // Connection-status-changed callback — required in both modes. A member so
    // it can take the address of the private s_on_connection_changed.
    SteamNetworkingUtils()->SetGlobalConfigValuePtr(
        k_ESteamNetworkingConfig_Callback_ConnectionStatusChanged,
        reinterpret_cast<void*>(&XrrLink::s_on_connection_changed));

    // SDR + ICE + STUN are Steam-SDK-only — standalone GNS has no Valve relay
    // network and no Steam-credential-driven ICE. Skip cleanly in Gns mode.
    if (xrr::transport::has_relay())
    {
        SteamNetworkingUtils()->SetGlobalCallback_SteamRelayNetworkStatusChanged(&s_on_sdr_status_changed);

        // SDR warm-up — async fetch of relay certs + pinging. Must complete before
        // ConnectP2P can succeed (else it returns invalid handle).
        SteamNetworkingUtils()->InitRelayNetworkAccess();
    }

    if (xrr::transport::has_p2p())
    {
        // ICE direct-UDP P2P fallback. Without this, transport is SDR-only, and if
        // Valve's relay refuses to route, the connection times out with no fallback.
        SteamNetworkingUtils()->SetGlobalConfigValueInt32(
            k_ESteamNetworkingConfig_P2P_Transport_ICE_Enable,
            k_nSteamNetworkingConfig_P2P_Transport_ICE_Enable_All);

        // STUN servers — required for ICE to discover the host's public address
        // through NAT.
        SteamNetworkingUtils()->SetGlobalConfigValueString(
            k_ESteamNetworkingConfig_P2P_STUN_ServerList,
            "stun.l.google.com:19302,stun1.l.google.com:19302,stun.stunprotocol.org:3478");
    }
}

// ── Steam overlay "Join Game" ─────────────────────────────────────────────────

// Fires on the Steam callback thread (mt_SteamCallbackThread, device.cpp) and
// parses "+connect <id>" into the link's pending slot; the main thread connects.
// A free listener rather than a member so xrr_link.h — and through it the
// manager header and its ~70 includers — never needs <steam/isteamfriends.h>.
struct XrrOverlayJoinListener
{
    STEAM_CALLBACK_MANUAL(XrrOverlayJoinListener, on_join_requested,
                          GameRichPresenceJoinRequested_t,
                          m_cb_join_requested);
    // The link is handed over rather than looked up. Register/Unregister are the
    // only ordering between this pointer's writer (the main thread) and its
    // reader (the Steam callback thread).
    void arm(XrrLink* link)
    {
        m_link  = link;
        m_armed = true;
        m_cb_join_requested.Register(this, &XrrOverlayJoinListener::on_join_requested);
    }

    // ~XrrLink calls this. Left to the static's own destructor it would run at
    // CRT teardown, after SteamAPI_Shutdown() — which x_ray.cpp calls on the very
    // next line after the shutdown that destroys the link.
    void disarm()
    {
        if (!m_armed) return;
        m_armed = false;
        m_cb_join_requested.Unregister();
        m_link = nullptr;
    }

    bool     m_armed{ false };
    XrrLink* m_link{ nullptr };
};
static XrrOverlayJoinListener s_overlay_join;

void XrrOverlayJoinListener::on_join_requested(GameRichPresenceJoinRequested_t* p)
{
    const char* arg = p ? p->m_rgchConnect : nullptr;
    if (!arg || strncmp(arg, "+connect ", 9) != 0)
    {
        Msg("[xrRazom] on_join_requested: unrecognized connect string '%s'",
            arg ? arg : "(null)");
        return;
    }
    u64 id = strtoull(arg + 9, nullptr, 10);
    if (!id) return;
    Msg("[xrRazom] join_requested via Steam overlay: steam64=%llu", id);
    if (s_overlay_join.m_link)
        s_overlay_join.m_link->set_pending_join_steam64(id);
}

// ── Lifetime ──────────────────────────────────────────────────────────────────

XrrLink::XrrLink()
{
    s_instance = this;
    // LAN ID is the persistent fallback identity; transport::self_id() picks
    // SteamID over it when Steam is up. We keep both — m_is_lan can force LAN
    // ID even when Steam is available (testing on the same machine).
    m_lan_id = xrr::transport::lan_id();

    // Steam overlay-join is meaningful only with the Steam Friends pipe up.
    if (xrr::transport::has_friends())
        s_overlay_join.arm(this);

    m_poll_running = true;
    m_poll_thread  = std::thread(&XrrLink::poll_loop, this);
}

XrrLink::~XrrLink()
{
    // Ordered, not incidental: stop new Steam-thread dispatches, then the poll
    // thread, then drop s_instance — so no callback can reach a half-destroyed
    // link, and none is left armed past this teardown.
    s_overlay_join.disarm();
    m_poll_running = false;
    if (m_poll_thread.joinable())
        m_poll_thread.join();
    s_instance = nullptr;
}

void XrrLink::poll_loop()
{
    while (m_poll_running.load(std::memory_order_relaxed))
    {
        if (auto* sockets = SteamNetworkingSockets())
            sockets->RunCallbacks();

        // Drain hello — set by on_connection_changed, sent here outside the callback.
        u32 conn = m_pending_hello_conn.exchange(k_HSteamNetConnection_Invalid);
        if (conn != k_HSteamNetConnection_Invalid)
        {
            // Never read the manager's m_nickname xr_string here — set_nickname
            // reassigns it on the main thread. Use the fixed snapshot.
            char nick[64];
            {
                std::lock_guard<std::mutex> lk(m_handoff_mutex);
                xr_strcpy(nick, sizeof(nick), m_nickname_hello);
            }
            xrr_send_hello(static_cast<HSteamNetConnection>(conn), self_id(), nick);
            Msg("[xrRazom] Connected to host, HELLO sent");
            m_pending_client_connected = true;
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
}

// ── Identity ──────────────────────────────────────────────────────────────────

u64 XrrLink::self_id() const
{
    if (!m_is_lan)
    {
        auto* u = SteamUser();
        if (u)
        {
            u64 id = u->GetSteamID().ConvertToUint64();
            if (id != 0) return id;
        }
    }
    return m_lan_id;
}

void XrrLink::set_hello_nickname(pcstr name)
{
    std::lock_guard<std::mutex> lk(m_handoff_mutex);
    xr_strcpy(m_nickname_hello, sizeof(m_nickname_hello), name ? name : "Player");
}

// ── Session establishment ─────────────────────────────────────────────────────

void XrrLink::open_listen_steam(u16 virtual_port)
{
    m_poll_group = SteamNetworkingSockets()->CreatePollGroup();
    const bool listen_ok = m_server.open_listen_socket(virtual_port, &XrrLink::s_on_connection_changed);
    Msg("[xrRazom] Listen socket on virtual port %u: %s (handle=%u)",
        virtual_port, listen_ok ? "OK" : "FAILED", (u32)m_server.socket());
}

void XrrLink::open_listen_lan(u16 port)
{
    m_is_lan     = true;
    m_poll_group = SteamNetworkingSockets()->CreatePollGroup();
    const bool ok = m_server.open_listen_socket_ip(port, &XrrLink::s_on_connection_changed);
    Msg("[xrRazom] LAN listen socket on port %u: %s (handle=%u)",
        port, ok ? "OK" : "FAILED", m_server.socket());
}

bool XrrLink::connect_steam(u64 host_steam64, u16 virtual_port)
{
    SteamNetworkingIdentity id;
    id.SetSteamID64(host_steam64);
    const bool ok = m_client.connect(id, virtual_port, &XrrLink::s_on_connection_changed);
    Msg("[xrRazom] Connecting to host steam64=%llu port=%u: %s (handle=%u)",
        host_steam64, virtual_port, ok ? "OK" : "FAILED", m_client.connection());
    return ok;
}

bool XrrLink::connect_lan(pcstr addr_port)
{
    m_client.disconnect();   // drop any stale handle before the new connect
    const bool ok = m_client.connect_ip(addr_port, &XrrLink::s_on_connection_changed);
    // Latched only on success: close_session is the sole reset, and a join that
    // never opened a handle never reaches it.
    if (ok) m_is_lan = true;
    Msg("[xrRazom] Connecting to LAN host at %s: %s (handle=%u)",
        addr_port, ok ? "OK" : "FAILED", m_client.connection());
    return ok;
}

void XrrLink::close_session(bool hosting, const xr_vector<HSteamNetConnection>& peer_conns)
{
    if (hosting)
    {
        for (HSteamNetConnection conn : peer_conns)
            SteamNetworkingSockets()->CloseConnection(conn, 0, "session_end", true);
        // poll_loop() calls RunCallbacks() every 50 ms — give it time to flush
        // the close frames over the listen socket's UDP transport before we tear
        // that transport down.
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        m_server.close_listen_socket();
    }
    else
    {
        // Linger, same reason as the host's close above: the pstor flush and
        // m_data harvest were queued microseconds ago and the poll thread hasn't
        // flushed them yet — closing without linger discards them. Nothing tears
        // the client transport down here; the poll thread flushes it during unload.
        m_client.disconnect(/*linger*/ true);
    }

    // Destroy poll group — created by the two open_listen_* calls, never torn down elsewhere.
    if (m_poll_group != k_HSteamNetPollGroup_Invalid)
    {
        SteamNetworkingSockets()->DestroyPollGroup(m_poll_group);
        m_poll_group = k_HSteamNetPollGroup_Invalid;
    }
    // Identity too: m_is_lan belongs to the session, and self_id() must go back
    // to reporting the Steam id once this one is over.
    m_is_lan = false;
}

// ── Main-thread drains ────────────────────────────────────────────────────────

void XrrLink::drain_accepts(bool hosting)
{
    xr_vector<u32> accepts;
    {
        std::lock_guard<std::mutex> lk(m_handoff_mutex);
        std::swap(accepts, m_pending_accepts);
    }
    for (u32 conn_raw : accepts)
    {
        const HSteamNetConnection conn = static_cast<HSteamNetConnection>(conn_raw);
        if (!hosting)
        {
            // Session ended between callback and drain — reject cleanly.
            SteamNetworkingSockets()->CloseConnection(conn, 0, "not_hosting", false);
            continue;
        }
        EResult acc = SteamNetworkingSockets()->AcceptConnection(conn);
        bool pg_ok = false;
        if (m_poll_group != k_HSteamNetPollGroup_Invalid)
            pg_ok = SteamNetworkingSockets()->SetConnectionPollGroup(conn, m_poll_group);
        Msg("[xrRazom] Host accepted incoming conn=%u: AcceptConnection=%d poll_group_set=%d",
            conn, (int)acc, (int)pg_ok);
    }
}

void XrrLink::take_disconnects(xr_vector<u32>& out)
{
    std::lock_guard<std::mutex> lk(m_handoff_mutex);
    std::swap(out, m_pending_disconnects);
}

u64 XrrLink::take_steam_join()
{
    return m_pending_join_steam64.exchange(0, std::memory_order_relaxed);
}

bool XrrLink::take_client_connected()
{
    return m_pending_client_connected.exchange(false);
}

bool XrrLink::take_session_lost(xr_string& out_reason)
{
    if (!m_pending_session_lost.exchange(false))
        return false;
    out_reason = m_pending_close_reason;
    m_pending_close_reason[0] = 0;
    return true;
}

bool XrrLink::has_parked_lost_conn() const
{
    return m_pending_lost_conn.load(std::memory_order_relaxed) != k_HSteamNetConnection_Invalid;
}

void XrrLink::drain_lost_connection(xr_vector<xr_vector<u8>>& out)
{
    const HSteamNetConnection conn = static_cast<HSteamNetConnection>(
        m_pending_lost_conn.exchange(k_HSteamNetConnection_Invalid));
    if (conn == k_HSteamNetConnection_Invalid)
        return;

    for (;;)
    {
        SteamNetworkingMessage_t* msgs[16];
        const int n = SteamNetworkingSockets()->ReceiveMessagesOnConnection(conn, msgs, 16);
        if (n <= 0) break;
        for (int i = 0; i < n; ++i)
        {
            if (msgs[i]->m_cbSize > 0)
            {
                const auto* p = static_cast<const u8*>(msgs[i]->m_pData);
                out.emplace_back();
                out.back().assign(p, p + msgs[i]->m_cbSize);
            }
            msgs[i]->Release();
        }
    }
    SteamNetworkingSockets()->CloseConnection(conn, 0, nullptr, false);
}

void XrrLink::clear_handoff()
{
    {
        std::lock_guard<std::mutex> lk(m_handoff_mutex);
        m_pending_disconnects.clear();
        m_pending_accepts.clear();
    }
    m_pending_client_connected.store(false);
    m_pending_session_lost.store(false);
    m_pending_close_reason[0] = 0;
    // A HELLO the GNS callback queued would otherwise go out on the closed
    // connection and re-raise m_pending_client_connected (spurious OnConnected).
    m_pending_hello_conn.store(k_HSteamNetConnection_Invalid);
}

int XrrLink::receive_host(SteamNetworkingMessage_t** out, int max)
{
    if (m_poll_group == k_HSteamNetPollGroup_Invalid)
        return 0;
    return SteamNetworkingSockets()->ReceiveMessagesOnPollGroup(m_poll_group, out, max);
}

int XrrLink::receive_peer(SteamNetworkingMessage_t** out, int max)
{
    if (!m_client.is_connected())
        return 0;
    return SteamNetworkingSockets()->ReceiveMessagesOnConnection(m_client.connection(), out, max);
}

// ── Send ──────────────────────────────────────────────────────────────────────

void XrrLink::send_to_host(bool reliable, XrrMsgType type, const xr_vector<u8>& payload)
{
    if (!m_client.is_connected()) return;

    xr_vector<u8> pkt;
    pkt.push_back(static_cast<u8>(type));
    pkt.insert(pkt.end(), payload.begin(), payload.end());

    const EResult res = send_raw(m_client.connection(), pkt, reliable);
    // Loud on failure — same contract as XrrRpcDispatcher::send_reliable.
    if (reliable && res != k_EResultOK)
        Msg("![xrRazom][RPC] RELIABLE SEND FAILED type=0x%02X (%u bytes) res=%d — host will desync",
            (u32)static_cast<u8>(type), (u32)pkt.size(), (int)res);
}

EResult XrrLink::send_raw(HSteamNetConnection conn, const xr_vector<u8>& packet, bool reliable)
{
    return SteamNetworkingSockets()->SendMessageToConnection(
        conn,
        packet.data(), packet.size(),
        reliable ? k_nSteamNetworkingSend_Reliable : k_nSteamNetworkingSend_Unreliable,
        nullptr);
}

// ── GNS connection state callback ─────────────────────────────────────────────

void XrrLink::s_on_connection_changed(SteamNetConnectionStatusChangedCallback_t* info)
{
    if (s_instance) s_instance->on_connection_changed(info);
}

void XrrLink::on_connection_changed(SteamNetConnectionStatusChangedCallback_t* info)
{
    // Runs on the GNS poll thread. Everything it reaches is a member of this
    // type: incoming conns are classified by their listen socket rather than by
    // the manager's m_is_host, and every main-thread reaction is handed over
    // through the mutex-guarded queues above.
    const auto newState = info->m_info.m_eState;
    const auto oldState = info->m_eOldState;
    const HSteamNetConnection conn = info->m_hConn;
    const bool inbound = info->m_info.m_hListenSocket != k_HSteamListenSocket_Invalid;
    Msg("[xrRazom] on_connection_changed: %d->%d conn=%u inbound=%d",
        (int)oldState, (int)newState, conn, (int)inbound);

    // On Connected: log the selected transport + relay (SDR vs ICE direct UDP).
    // On Closed: log the end reason + Steam's debug message — primary diagnostic
    // for connect failures and mid-session drops.
    const auto& ci = info->m_info;
    if (newState == k_ESteamNetworkingConnectionState_Connected)
    {
        Msg("[xrRazom]   transport='%s' pop_relay=%u",
            ci.m_szConnectionDescription, (u32)ci.m_idPOPRelay);
    }
    else if (newState == k_ESteamNetworkingConnectionState_ClosedByPeer ||
             newState == k_ESteamNetworkingConnectionState_ProblemDetectedLocally)
    {
        Msg("[xrRazom]   end_reason=%d end_dbg='%s'", ci.m_eEndReason, ci.m_szEndDebug);
    }

    if (inbound)
    {
        if (newState == k_ESteamNetworkingConnectionState_Connecting)
        {
            // Defer AcceptConnection + poll-group assignment to the main thread —
            // m_poll_group is destroyed by end_session() concurrently with this
            // callback, and AcceptConnection on a dead group handle is UB.
            std::lock_guard<std::mutex> lk(m_handoff_mutex);
            m_pending_accepts.push_back(static_cast<u32>(conn));
        }
        else if (newState == k_ESteamNetworkingConnectionState_ClosedByPeer ||
                 newState == k_ESteamNetworkingConnectionState_ProblemDetectedLocally)
        {
            // Stash the raw conn only — conn→netid needs the player manager,
            // which the main thread mutates. Resolved by take_disconnects's caller.
            {
                std::lock_guard<std::mutex> lk(m_handoff_mutex);
                m_pending_disconnects.push_back(static_cast<u32>(conn));
            }
            SteamNetworkingSockets()->CloseConnection(conn, 0, nullptr, false);
        }
    }
    else
    {
        if (newState == k_ESteamNetworkingConnectionState_Connected &&
            (oldState == k_ESteamNetworkingConnectionState_FindingRoute ||
             oldState == k_ESteamNetworkingConnectionState_Connecting))
        {
            // Queue HELLO — sent from poll_loop() outside the GNS callback context.
            m_pending_hello_conn = static_cast<u32>(conn);
        }
        else if (newState == k_ESteamNetworkingConnectionState_ClosedByPeer ||
                 newState == k_ESteamNetworkingConnectionState_ProblemDetectedLocally)
        {
            if (conn != m_client.connection())
            {
                Msg("[xrRazom] Ignoring stale close event for conn=%u (current=%u)",
                    conn, (u32)m_client.connection());
                return;
            }
            Msg("[xrRazom] Disconnected from host: %s", info->m_info.m_szEndDebug);
            xr_strcpy(m_pending_close_reason, sizeof(m_pending_close_reason),
                      info->m_info.m_szEndDebug);
            // Keep the handle for the main-thread drain — messages the host
            // flushed right before closing (HELLO_MODS_DIFF) are still in this
            // connection's receive queue.
            m_pending_lost_conn.store(static_cast<u32>(conn));
            m_client.assign_connection(k_HSteamNetConnection_Invalid);
            m_pending_session_lost.store(true);
        }
    }
}

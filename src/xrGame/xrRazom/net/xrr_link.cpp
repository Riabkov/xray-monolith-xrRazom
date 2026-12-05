#include "stdafx.h"
#include "xrr_link.h"
#include "xrr_net_handshake.h"
#include "xrr_transport.h"
#include <steam/isteamuser.h>
#include <steam/isteamfriends.h>
#include <steam/isteamnetworkingutils.h>
#include <chrono>

XrrLink* XrrLink::s_instance = nullptr;

// Transport init

static void s_on_sdr_status_changed(SteamRelayNetworkStatus_t* status)
{
    if (!status) return;
    static int s_last_avail = -1;
    if (status->m_eAvail == s_last_avail) return;
    s_last_avail = status->m_eAvail;
    Msg("[xrRazom] SDR avail=%d (%s)", (int)status->m_eAvail, status->m_debugMsg);
}

void XrrLink::init_gns()
{
    using xrr::transport::Mode;
    if (xrr::transport::mode() == Mode::None)
    {
        Msg("![xrRazom] init_gns skipped — no transport available; co-op networking disabled this run");
        return;
    }

    SteamNetworkingUtils()->SetGlobalConfigValuePtr(
        k_ESteamNetworkingConfig_Callback_ConnectionStatusChanged,
        reinterpret_cast<void*>(&XrrLink::s_on_connection_changed));

    if (xrr::transport::has_relay())
    {
        SteamNetworkingUtils()->SetGlobalCallback_SteamRelayNetworkStatusChanged(&s_on_sdr_status_changed);

        // Async; ConnectP2P returns an invalid handle until it completes.
        SteamNetworkingUtils()->InitRelayNetworkAccess();
    }

    if (xrr::transport::has_p2p())
    {
        // Direct-UDP fallback for when the relay refuses to route.
        SteamNetworkingUtils()->SetGlobalConfigValueInt32(
            k_ESteamNetworkingConfig_P2P_Transport_ICE_Enable,
            k_nSteamNetworkingConfig_P2P_Transport_ICE_Enable_All);

        SteamNetworkingUtils()->SetGlobalConfigValueString(
            k_ESteamNetworkingConfig_P2P_STUN_ServerList,
            "stun.l.google.com:19302,stun1.l.google.com:19302,stun.stunprotocol.org:3478");
    }
}

// Steam overlay "Join Game"

// Fires on the Steam callback thread. A free listener so xrr_link.h need not
// include <steam/isteamfriends.h>.
struct XrrOverlayJoinListener
{
    STEAM_CALLBACK_MANUAL(XrrOverlayJoinListener, on_join_requested,
                          GameRichPresenceJoinRequested_t,
                          m_cb_join_requested);
    // Register/Unregister are the only ordering between m_link's writer (main
    // thread) and its reader (Steam callback thread).
    void arm(XrrLink* link)
    {
        m_link  = link;
        m_armed = true;
        m_cb_join_requested.Register(this, &XrrOverlayJoinListener::on_join_requested);
    }

    // Must run before SteamAPI_Shutdown(); the static's own destructor would run
    // after it, at CRT teardown.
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

void XrrOverlayJoinListener::on_join_requested(GameRichPresenceJoinRequested_t* request)
{
    const char* arg = request ? request->m_rgchConnect : nullptr;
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

// Lifetime

XrrLink::XrrLink()
{
    s_instance = this;
    m_lan_id = xrr::transport::lan_id();

    if (xrr::transport::has_friends())
        s_overlay_join.arm(this);

    m_poll_running = true;
    m_poll_thread  = std::thread(&XrrLink::poll_loop, this);
}

XrrLink::~XrrLink()
{
    // Order matters: no callback may reach a half-destroyed link.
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

        u32 conn = m_pending_hello_conn.exchange(k_HSteamNetConnection_Invalid);
        if (conn != k_HSteamNetConnection_Invalid)
        {
            char nick[64];
            {
                std::lock_guard<std::mutex> lk(m_handoff_mutex);
                xr_strcpy(nick, sizeof(nick), m_nickname_hello);
            }
            if (m_trial.connection() == static_cast<HSteamNetConnection>(conn))
            {
                xrr_send_hello(static_cast<HSteamNetConnection>(conn), m_trial_self_id.load(), nick);
                Msg("[xrRazom] join trial: connected to host, HELLO sent");
            }
            else
            {
                xrr_send_hello(static_cast<HSteamNetConnection>(conn), self_id(), nick);
                // A refused HELLO may already have lost the link.
                if (m_client.connection() == static_cast<HSteamNetConnection>(conn))
                {
                    Msg("[xrRazom] Connected to host, HELLO sent");
                    m_pending_client_connected = true;
                }
            }
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
}

// Identity

u64 XrrLink::self_id() const
{
    if (!m_is_lan)
    {
        auto* user = SteamUser();
        if (user)
        {
            u64 id = user->GetSteamID().ConvertToUint64();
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

// Session establishment

// Accepts drain on the main thread, so the poll group may follow the socket.
// A failed listen arms nothing: close_session is the sole reset and never runs for it.
bool XrrLink::open_listen_steam(u16 virtual_port)
{
    const bool listen_ok = m_server.open_listen_socket(virtual_port, &XrrLink::s_on_connection_changed);
    Msg("%s[xrRazom] Listen socket on virtual port %u: %s (handle=%u)", listen_ok ? "" : "!",
        virtual_port, listen_ok ? "OK" : "FAILED", (u32)m_server.socket());
    if (listen_ok)
        m_poll_group = SteamNetworkingSockets()->CreatePollGroup();
    return listen_ok;
}

bool XrrLink::open_listen_lan(u16 port)
{
    const bool ok = m_server.open_listen_socket_ip(port, &XrrLink::s_on_connection_changed);
    Msg("%s[xrRazom] LAN listen socket on port %u: %s (handle=%u)", ok ? "" : "!",
        port, ok ? "OK" : "FAILED", m_server.socket());
    if (ok)
    {
        m_is_lan     = true;
        m_poll_group = SteamNetworkingSockets()->CreatePollGroup();
    }
    return ok;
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
    m_client.disconnect();
    const bool ok = m_client.connect_ip(addr_port, &XrrLink::s_on_connection_changed);
    // close_session is the sole reset, and a failed join never reaches it.
    if (ok) m_is_lan = true;
    Msg("[xrRazom] Connecting to LAN host at %s: %s (handle=%u)",
        addr_port, ok ? "OK" : "FAILED", m_client.connection());
    return ok;
}

u64 XrrLink::host_steam64() const
{
    SteamNetConnectionInfo_t info;
    if (!m_client.is_connected() || !SteamNetworkingSockets()->GetConnectionInfo(m_client.connection(), &info))
        return 0;
    return info.m_identityRemote.GetSteamID64();
}

// Join trial

bool XrrLink::start_trial_steam(u64 host_steam64, u16 virtual_port)
{
    close_trial(nullptr);
    const u64 steam_id = SteamUser() ? SteamUser()->GetSteamID().ConvertToUint64() : 0;
    m_trial_self_id = steam_id ? steam_id : m_lan_id;
    m_trial_lan     = false;

    SteamNetworkingIdentity id;
    id.SetSteamID64(host_steam64);
    const bool ok = m_trial.connect(id, virtual_port, &XrrLink::s_on_connection_changed);
    Msg("[xrRazom] join trial: connecting to host steam64=%llu port=%u: %s (handle=%u)",
        host_steam64, virtual_port, ok ? "OK" : "FAILED", m_trial.connection());
    return ok;
}

bool XrrLink::start_trial_lan(pcstr addr_port)
{
    close_trial(nullptr);
    m_trial_self_id = m_lan_id;
    m_trial_lan     = true;

    const bool ok = m_trial.connect_ip(addr_port, &XrrLink::s_on_connection_changed);
    Msg("[xrRazom] join trial: connecting to LAN host at %s: %s (handle=%u)",
        addr_port, ok ? "OK" : "FAILED", m_trial.connection());
    return ok;
}

int XrrLink::receive_trial(SteamNetworkingMessage_t** out, int max)
{
    if (!m_trial.is_connected())
        return 0;
    return SteamNetworkingSockets()->ReceiveMessagesOnConnection(m_trial.connection(), out, max);
}

bool XrrLink::take_trial_lost(xr_string& out_reason, xr_vector<xr_vector<u8>>& salvaged)
{
    const HSteamNetConnection conn = static_cast<HSteamNetConnection>(
        m_trial_lost_conn.exchange(k_HSteamNetConnection_Invalid));
    if (conn == k_HSteamNetConnection_Invalid)
        return false;
    out_reason = m_trial_close_reason;
    m_trial_close_reason[0] = 0;

    for (;;)
    {
        SteamNetworkingMessage_t* msgs[16];
        const int count = SteamNetworkingSockets()->ReceiveMessagesOnConnection(conn, msgs, 16);
        if (count <= 0) break;
        for (int i = 0; i < count; ++i)
        {
            if (msgs[i]->m_cbSize > 0)
            {
                const auto* data = static_cast<const u8*>(msgs[i]->m_pData);
                salvaged.emplace_back();
                salvaged.back().assign(data, data + msgs[i]->m_cbSize);
            }
            msgs[i]->Release();
        }
    }
    SteamNetworkingSockets()->CloseConnection(conn, 0, nullptr, false);
    return true;
}

void XrrLink::close_trial(pcstr reason)
{
    const HSteamNetConnection conn = m_trial.connection();
    if (conn != k_HSteamNetConnection_Invalid && m_trial.release(conn))
        SteamNetworkingSockets()->CloseConnection(conn, 0, reason, false);
    // A loss the manager never took still holds its handle.
    const u32 lost = m_trial_lost_conn.exchange(k_HSteamNetConnection_Invalid);
    if (lost != k_HSteamNetConnection_Invalid)
        SteamNetworkingSockets()->CloseConnection(static_cast<HSteamNetConnection>(lost), 0, nullptr, false);
}

// Adopt first, release second: a close racing the hand-off then lands on exactly one
// slot. If the trial's release wins it, the loss is the trial's, and m_client lets go.
bool XrrLink::adopt_trial()
{
    const HSteamNetConnection conn = m_trial.connection();
    if (conn == k_HSteamNetConnection_Invalid)
        return false;
    m_client.adopt(conn);
    if (!m_trial.release(conn))
    {
        m_client.release(conn);
        return false;
    }
    m_is_lan = m_trial_lan;
    m_pending_client_connected = true;
    return true;
}

void XrrLink::close_session(bool hosting, const xr_vector<HSteamNetConnection>& peer_conns)
{
    if (hosting)
    {
        for (HSteamNetConnection conn : peer_conns)
            SteamNetworkingSockets()->CloseConnection(conn, 0, "ui_xrr_host_ended_session", true);
        // Lets the poll thread (RunCallbacks every 50 ms) flush the close frames
        // before the listen socket's transport goes.
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        m_server.close_listen_socket();
    }
    else
    {
        // The pstor flush and m_data harvest were just queued and not yet flushed.
        m_client.disconnect(/*linger*/ true);
    }

    if (m_poll_group != k_HSteamNetPollGroup_Invalid)
    {
        SteamNetworkingSockets()->DestroyPollGroup(m_poll_group);
        m_poll_group = k_HSteamNetPollGroup_Invalid;
    }
    m_is_lan = false;
}

// Main-thread drains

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
            SteamNetworkingSockets()->CloseConnection(conn, 0, "ui_xrr_host_ended_session", false);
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

bool XrrLink::close_peer(HSteamNetConnection conn, pcstr reason)
{
    if (!SteamNetworkingSockets()->CloseConnection(conn, 0, reason, false)) return false;
    std::lock_guard<std::mutex> lk(m_handoff_mutex);
    m_pending_disconnects.push_back(static_cast<u32>(conn));
    return true;
}

u64 XrrLink::take_steam_join()
{
    return m_pending_join_steam64.exchange(0, std::memory_order_relaxed);
}

bool XrrLink::take_client_connected()
{
    return m_pending_client_connected.exchange(false);
}

// The link still acks, so a linger delivers what was queued ahead of the refusal; the
// release is the one-winner hand-off shared with the remote-close callback.
bool XrrLink::lose_host(pcstr reason)
{
    const HSteamNetConnection conn = m_client.connection();
    if (conn == k_HSteamNetConnection_Invalid || !m_client.release(conn)) return false;
    xr_strcpy(m_pending_close_reason, sizeof(m_pending_close_reason), reason);
    m_host_lost_locally.store(true);
    m_pending_session_lost.store(true);
    SteamNetworkingSockets()->CloseConnection(conn, k_ESteamNetConnectionEnd_App_Generic,
                                              "send buffer full", true);
    return true;
}

bool XrrLink::take_session_lost(xr_string& out_reason)
{
    if (!m_pending_session_lost.exchange(false))
        return false;
    out_reason = m_pending_close_reason;
    m_pending_close_reason[0] = 0;
    return true;
}

bool XrrLink::has_lost_link() const
{
    return m_host_lost_locally.load()
        || m_pending_lost_conn.load(std::memory_order_relaxed) != k_HSteamNetConnection_Invalid;
}

void XrrLink::drain_lost_connection(xr_vector<xr_vector<u8>>& out)
{
    m_host_lost_locally.store(false);
    const HSteamNetConnection conn = static_cast<HSteamNetConnection>(
        m_pending_lost_conn.exchange(k_HSteamNetConnection_Invalid));
    if (conn == k_HSteamNetConnection_Invalid)
        return;

    for (;;)
    {
        SteamNetworkingMessage_t* msgs[16];
        const int count = SteamNetworkingSockets()->ReceiveMessagesOnConnection(conn, msgs, 16);
        if (count <= 0) break;
        for (int i = 0; i < count; ++i)
        {
            if (msgs[i]->m_cbSize > 0)
            {
                const auto* data = static_cast<const u8*>(msgs[i]->m_pData);
                out.emplace_back();
                out.back().assign(data, data + msgs[i]->m_cbSize);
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
    m_host_lost_locally.store(false);
    m_pending_client_connected.store(false);
    m_pending_session_lost.store(false);
    m_pending_close_reason[0] = 0;
    // A join trial's HELLO outlives the session the trial is about to leave.
    u32 hello = m_pending_hello_conn.load();
    if (hello != static_cast<u32>(m_trial.connection()))
        m_pending_hello_conn.compare_exchange_strong(hello, k_HSteamNetConnection_Invalid);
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

// Send

bool XrrLink::send_to_host(bool reliable, XrrMsgType type, const xr_vector<u8>& payload)
{
    if (!m_client.is_connected()) return false;

    if (reliable)
        return XrrRpcDispatcher::send_reliable(m_client.connection(), type, payload);
    XrrRpcDispatcher::send_unreliable(m_client.connection(), type, payload);
    return true;
}

EResult XrrLink::send_raw(HSteamNetConnection conn, const xr_vector<u8>& packet, bool reliable)
{
    return SteamNetworkingSockets()->SendMessageToConnection(
        conn,
        packet.data(), packet.size(),
        reliable ? k_nSteamNetworkingSend_Reliable : k_nSteamNetworkingSend_Unreliable,
        nullptr);
}

// GNS connection state callback

void XrrLink::s_on_connection_changed(SteamNetConnectionStatusChangedCallback_t* info)
{
    if (s_instance) s_instance->on_connection_changed(info);
}

void XrrLink::on_connection_changed(SteamNetConnectionStatusChangedCallback_t* info)
{
    // Runs on the GNS poll thread: touches only members, and hands every
    // main-thread reaction over through the handoff queues.
    const auto newState = info->m_info.m_eState;
    const auto oldState = info->m_eOldState;
    const HSteamNetConnection conn = info->m_hConn;
    const bool inbound = info->m_info.m_hListenSocket != k_HSteamListenSocket_Invalid;
    Msg("[xrRazom] on_connection_changed: %d->%d conn=%u inbound=%d",
        (int)oldState, (int)newState, conn, (int)inbound);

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
            // Accepted on the main thread: end_session may destroy m_poll_group
            // concurrently, and accepting onto a dead group is UB.
            std::lock_guard<std::mutex> lk(m_handoff_mutex);
            m_pending_accepts.push_back(static_cast<u32>(conn));
        }
        else if (newState == k_ESteamNetworkingConnectionState_ClosedByPeer ||
                 newState == k_ESteamNetworkingConnectionState_ProblemDetectedLocally)
        {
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
            m_pending_hello_conn = static_cast<u32>(conn);
        }
        else if (newState == k_ESteamNetworkingConnectionState_ClosedByPeer ||
                 newState == k_ESteamNetworkingConnectionState_ProblemDetectedLocally)
        {
            // A join trial's close never touches the session (adopt_trial releases the
            // trial last, so this test comes first).
            if (m_trial.release(conn))
            {
                Msg("[xrRazom] join trial: connection closed: %s", info->m_info.m_szEndDebug);
                xr_strcpy(m_trial_close_reason, sizeof(m_trial_close_reason),
                          info->m_info.m_szEndDebug);
                m_trial_lost_conn.store(static_cast<u32>(conn));
                return;
            }
            if (!m_client.release(conn))
            {
                Msg("[xrRazom] Ignoring stale close event for conn=%u (current=%u)",
                    conn, (u32)m_client.connection());
                return;
            }
            Msg("[xrRazom] Disconnected from host: %s", info->m_info.m_szEndDebug);
            xr_strcpy(m_pending_close_reason, sizeof(m_pending_close_reason),
                      info->m_info.m_szEndDebug);
            m_pending_lost_conn.store(static_cast<u32>(conn));
            m_pending_session_lost.store(true);
        }
    }
}

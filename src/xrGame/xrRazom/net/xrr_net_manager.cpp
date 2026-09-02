#include "stdafx.h"
#include "pch_script.h"
#include "xrr_net_manager.h"
#include "xrr_net_handshake.h"
#include "xrr_net_rpc.h"
#include "xrr_perf_probe.h"   // xrr_probe_frame() — per-tick stutter/timer probe
#include "xrr_net_health.h"
#include "xrr_transport.h"  // single-point transport (Steam SDK or standalone GNS)
#include "../core/xrr_engine_bridge.h"
#include "../core/xrr_lua_call.h"
#include "../core/xrr_perf_stats.h"   // always-on workload counters
#include "../core/xrr_id_space.h"     // shared-ID-space high-water telemetry
#include "../player/xrr_player_sync.h"
#include "../mirror/xrr_mirror_helpers.h"  // xrr_dummy_is_scoped — scope crow tier
#include "../sync/xrr_mcm_sync.h"        // host-authored MCM overlay (session-scoped)
#include "../sync/xrr_pda_sync.h"
#include "../sync/xrr_squad_sync.h"
#include "../sync/xrr_container_sync.h"
#include "../sync/xrr_possession.h"   // gear reservations + death settlement
#include "../sync/xrr_entity_release.h"
#include "../sync/xrr_world_items.h"
#include "../sync/xrr_world_objects.h"
#include "../sync/xrr_world_seed.h"
#include "../sync/xrr_destroyable_sync.h"
#include "../sync/xrr_heli_sync.h"
#include "../sync/xrr_npc_lock.h"
#include "../sync/xrr_trade_sync.h"
#include "../sync/xrr_artifact_sync.h"
#include "../sync/xrr_telekinesis_sync.h"
#include "../sync/xrr_physics_sync.h"
#include "../sync/xrr_relation_sync.h"
#include "../sync/xrr_teleport_sync.h"
#include "../sync/xrr_tag_sync.h"
#include "../sync/xrr_chat.h"
#include "../sync/xrr_wounded.h"
#include "../sync/xrr_peer_pstor.h"
#include "../sync/xrr_world_mdata.h"
#include "../mirror/xrr_mirror_apply.h"
#include "xrr_rpc_monster_ability.h"
#include "../../xrEngine/defines.h"  // psDeviceFlags2 / rsAlwaysActive — co-op alt-tab guard
#include "../../xrSound/Sound.h"     // ::Sound->set_master_volume — hold-shroud mute
#include "Level.h"
#include "Actor.h"
#include "Actor_Flags.h"             // psActorFlags / AF_GODMODE_RT — hold-shroud god flag
#include "ai_object_location.h"
#include "ai_space.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "xrServer.h"
#include "xrMessages.h"
#include "map_manager.h"
#include "map_location.h"
#include "script_engine.h"
#include "xrServer_Objects_ALife_Monsters.h"
#include "../core/xrr_buf.h"
#include <steam/isteamuser.h>
#include <steam/isteamfriends.h>
#include <steam/isteamnetworkingsockets.h>
#include <steam/isteamnetworkingutils.h>
#include <steam/steamnetworkingtypes.h>
#include <algorithm>
#include <random>
#include <chrono>

XrrNetManager* XrrNetManager::s_instance = nullptr;

// xrr_net_unpause_for_multiplayer: declared in xrr_engine_bridge.h, defined in MainMenu.cpp.
extern string_path g_last_saved_game;
void xrr_tick_pending_news();

// Defined in xrr_relation_sync.cpp — host disguise-v2 suspicion evaluator
// (self-throttled ~4 Hz, no-op off host / without peers / before config push).
void xrr_disguise_host_tick();

// Defined in xrr_relation_sync.cpp — flushes the per-hit-coalesced
// RELATION_SYNC windows (no-op while no window is pending).
void xrr_relation_sync_flush_tick();

// Defined in xrr_relation_sync.cpp — ~500 ms host tick forwarding each proxy's
// cascade-earned rank/rep drift to its peer (PEER_PROGRESS_DELTA).
void xrr_peer_progress_delta_tick();

// Transport is brought up by xrr_steam_init() earlier in engine boot — either
// Steam SDK (full P2P/SDR/Friends) or standalone GameNetworkingSockets (LAN /
// direct-IP only). This routine only registers callbacks on the already-live
// transport and configures Steam-only features when applicable.

// ── Singleton ─────────────────────────────────────────────────────────────────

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

void XrrNetManager::init_gns()
{
    using xrr::transport::Mode;
    if (xrr::transport::mode() == Mode::None)
    {
        Msg("![xrRazom] init_gns skipped — no transport available; co-op networking disabled this run");
        return;
    }

    // Connection-status-changed callback — required in both modes. Registered
    // in member context so we can access private s_on_connection_changed.
    SteamNetworkingUtils()->SetGlobalConfigValuePtr(
        k_ESteamNetworkingConfig_Callback_ConnectionStatusChanged,
        reinterpret_cast<void*>(&XrrNetManager::s_on_connection_changed));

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

XrrNetManager* XrrNetManager::instance()
{
    if (!s_instance) s_instance = new XrrNetManager();
    return s_instance;
}

void XrrNetManager::destroy()
{
    delete s_instance;
    s_instance = nullptr;
}

XrrNetManager::XrrNetManager()
{
    // LAN ID is the persistent fallback identity; transport::self_id() picks
    // SteamID over it when Steam is up. We keep both — m_is_lan can force LAN
    // ID even when Steam is available (testing on the same machine).
    m_lan_id   = xrr::transport::lan_id();
    // xrr_player_name is the single source of truth, and it is already restored
    // from user.ltx by the time anything constructs us (execUserScript runs
    // before the device, the menu and the Lua VM). Never the Steam persona.
    m_nickname = g_xrr_player_name[0] ? g_xrr_player_name : "Player";
    xr_strcpy(m_nickname_hello, sizeof(m_nickname_hello), m_nickname.c_str());
    Msg("[xrRazom] self_id=%llu nickname=%s mode=%d",
        m_lan_id, m_nickname.c_str(), (int)xrr::transport::mode());

    // Seed the caches that mirror a setting. A fresh install has no user.ltx line
    // to replay, so this is the only thing that pushes the compiled defaults into
    // them. m_show_marks is ours, so it is seeded here rather than through
    // set_draw_player_marks — that one is edge-driven and compares against it.
    m_show_marks = xrr_setting(XRR_SET_SHOW_MARKS);
    xrr_settings_apply_all();

    // Steam overlay-join is meaningful only with the Steam Friends pipe up.
    if (xrr::transport::has_friends())
        m_cb_join_requested.Register(this, &XrrNetManager::on_join_requested);

    m_gns_poll_running = true;
    m_gns_poll_thread  = std::thread(&XrrNetManager::poll_loop, this);
}

XrrNetManager::~XrrNetManager()
{
    m_gns_poll_running = false;
    if (m_gns_poll_thread.joinable())
        m_gns_poll_thread.join();
}

void XrrNetManager::poll_loop()
{
    while (m_gns_poll_running.load(std::memory_order_relaxed))
    {
        if (auto* sockets = SteamNetworkingSockets())
            sockets->RunCallbacks();

        // Drain hello — set by on_connection_changed, sent here outside the callback.
        u32 conn = m_pending_hello_conn.exchange(k_HSteamNetConnection_Invalid);
        if (conn != k_HSteamNetConnection_Invalid)
        {
            // Never read the m_nickname xr_string here — set_nickname reassigns it
            // on the main thread. Use the fixed snapshot.
            char nick[64];
            {
                std::lock_guard<std::mutex> lk(m_pending_disc_mutex);
                xr_strcpy(nick, sizeof(nick), m_nickname_hello);
            }
            xrr_send_hello(static_cast<HSteamNetConnection>(conn),
                           get_my_snetid(), nick);
            Msg("[xrRazom] Connected to host, HELLO sent");
            m_pending_client_connected = true;
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
}

// ── Steam accessors ───────────────────────────────────────────────────────────

u64 XrrNetManager::get_my_snetid() const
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

pcstr XrrNetManager::get_nickname() const
{
    return m_nickname.c_str();
}

void XrrNetManager::set_nickname(pcstr name)
{
    m_nickname = (name && *name) ? name : "Player";
    // Keep the authored value in step so Options → xrRazom always shows the name
    // actually in use (a host-accepted rename sanitizes it). Persisting is the
    // caller's business — see xrr_settings_persist_player_name.
    xr_strcpy(g_xrr_player_name, sizeof(g_xrr_player_name), m_nickname.c_str());
    // Poll-thread HELLO snapshot — fixed buffer, mutex-guarded (see header).
    std::lock_guard<std::mutex> lk(m_pending_disc_mutex);
    xr_strcpy(m_nickname_hello, sizeof(m_nickname_hello), m_nickname.c_str());
}

bool XrrNetManager::has_peer_data_lua(pcstr nickname) const
{
    const PeerPlayerData* pd = m_peer_db.find(nickname);
    return pd && pd->has_character;
}

// ── Settings (plain setters — no GNS side effects per RE findings) ────────────

// Host post-transition settle window: after the host's own level finishes loading,
// wait this long before resuming the AI/physics broadcast and processing peers'
// CLIENT_READY, so entities have settled into place and aren't snapshotted
// mid-placement. Tunable; ~0.75 s covers the alife online/placement burst.
static constexpr u32 XRR_TRANSITION_SETTLE_MS = 750;

bool XrrNetManager::host_broadcast_settling() const noexcept
{
    return m_is_host && m_broadcast_resume_at != 0
        && Device.dwTimeGlobal < m_broadcast_resume_at;
}

void XrrNetManager::set_game_loaded(bool loaded)
{
    bool was = m_game_loaded;
    m_game_loaded = loaded;
    // Peer world unload: the generator dies with the world, so the lease
    // pool's reservations are gone — drop the bookkeeping. A fresh lease
    // arrives with the next world-entry's CLIENT_READY.
    if (!loaded && was && !m_is_host)
    {
        // Close the mint segment HERE, not at the next game_loaded: the reset
        // there would dump this world-unload's and the next entry's bootstrap
        // mints under one "bootstrap segment" label instead of two — the mislabel
        // that made pre-grant mints read as bootstrap allocation.
        xrr::idspace::reset_mint_stats("session segment");
        xrr::idspace::peer_clear_lease_pool("world unload");
    }
    Msg("[xrRazom] set_game_loaded(%s)  was=%s  queue=%u  is_host=%d",
        loaded ? "true" : "false", was ? "true" : "false",
        (u32)m_rpc.queue_size(), (int)m_is_host);
    if (loaded)
    {
        CActor* actor = Actor();
        u32 money = actor ? actor->get_money() : 0;
        Msg("[xrRazom] set_game_loaded(true): actor money=%u, pending_restore=%s",
            money, m_pending_restore.has_pending() ? "yes" : "no");

        // Peer mint census: the local world just finished loading. Everything
        // counted so far is bootstrap (statics load / autosave reload), not
        // session minting — close it out and start the segment that actually
        // sizes the lease pool. No-op on the host.
        if (!m_is_host)
        {
            xrr::idspace::reset_mint_stats("bootstrap segment (pre game_loaded)");
            xrr::idspace::peer_capture_frontier();   // original bootstrap frontier

            // Second seam for the LOAD_LEVEL lease: net_start2 only catches it on
            // a fresh join, not a save-load rejoin (LOAD_LEVEL lands mid-load) —
            // without this seam the stash sits pool-less until the next world.
            // Idempotent; MUST run after peer_capture_frontier (not counted as peer-local alloc).
            xrr::idspace::peer_apply_stashed_lease();

            // World seed AFTER the lease apply: seed ids sit below the host's
            // frontier, the lease block above it — disjoint by construction,
            // and the adopt probe inside the apply relies on that order.
            xrr::worldseed::peer_apply_stashed_seed();
        }

        // The rebuilt world is live — a save load's second LOAD_LEVEL (the gear
        // bundle) can no longer be mistaken for a fresh boot request.
        m_fresh_rejoin_in_flight = false;
        m_boot_in_flight         = false;

        // Host post-transition: the new level just went live. Arm the broadcast
        // settle so the AI/physics broadcast and deferred CLIENT_READY wait for
        // the engine to finish placing entities. Only set on a transition (via
        // on_host_level_change); initial join leaves m_host_post_transition false.
        if (m_host_post_transition)
        {
            m_broadcast_resume_at  = Device.dwTimeGlobal + XRR_TRANSITION_SETTLE_MS;
            m_host_post_transition = false;
            Msg("[xrRazom] HOST: post-transition broadcast settle armed (+%u ms)",
                XRR_TRANSITION_SETTLE_MS);

            // The inbound queue survived the transition (dispatch gated off while
            // game_loaded was false) and drains as the gate reopens. Any queued
            // PEER_LEVEL_REQUEST still names the level we just left — acting on it
            // would re-run the transition (double load screen); drop before dispatch.
            m_rpc.purge_type(XrrMsgType::PEER_LEVEL_REQUEST);
            m_level_change_in_flight = false;
        }
    }
    if (!loaded)
    {
        clear_pending_join();
        m_ai_broadcast.reset();   // drop cached state so first tick after load does a full send
        m_phys_broadcast.reset(); // drop tracked physics objects
        m_corpse_broadcast.reset(); // drop tracked corpses
        xrr_player_sync_reset();  // reset baseline so next tick sends a full heartbeat, not a delta
    }
}

// ── Host delegated-load main-menu block ───────────────────────────────────────
// Full rationale in xrr_engine_bridge.h. Suppresses CMainMenu::Activate(true)
// during a peer-delegated load_last_save — opening the menu mid-load frees the
// scripted page under a live input-stack pointer. Deadline is a safety net.
static bool s_host_menu_block       = false;
static u32  s_host_menu_block_until = 0;   // Device.dwTimeGlobal ms deadline

void xrr_arm_host_menu_block()
{
    s_host_menu_block       = true;
    s_host_menu_block_until = Device.dwTimeGlobal + 30000; // 30s safety net
}

void xrr_clear_host_menu_block()
{
    s_host_menu_block = false;
}

bool xrr_host_menu_blocked()
{
    if (!s_host_menu_block) return false;
    if (Device.dwTimeGlobal > s_host_menu_block_until)   // safety expiry
    {
        s_host_menu_block = false;
        return false;
    }
    return true;
}

// Host-services-peer-dialog window — see xrr_engine_bridge.h for the rationale.
// Plain bool, no safety deadline: unlike the menu block this is armed and cleared
// inside a single synchronous Lua callback (pcall-guarded on the give path), so it
// cannot survive the frame it was set in.
static bool s_peer_dialog_active = false;

void xrr_set_peer_dialog_active(bool on) { s_peer_dialog_active = on; }
bool xrr_peer_dialog_active()            { return s_peer_dialog_active; }

static pcstr xrr_lookup_dummy_name(u16 client_id)
{
    if (const CALifeSimulator* ca = ai().get_alife())
        if (CSE_Abstract* se = ca->objects().object(client_id, true))
            if (auto* trader = smart_cast<CSE_ALifeTraderAbstract*>(se))
                return trader->m_character_name.c_str();
    return "";
}

void XrrNetManager::set_draw_player_marks(bool marks, bool /*names*/)
{
    if (m_show_marks == marks) return;
    m_show_marks = marks;
    Msg("[xrRazom] show_marks = %s", marks ? "on" : "off");

    if (!g_pGameLevel) return;
    auto& mm = Level().MapManager();
    for (u16 client_id : m_dummies.client_ids())
    {
        const bool has = mm.HasMapLocation("green_location", client_id);
        // Only add a marker for a proxy whose alife se_object actually exists:
        // CMapLocation caches objects().object(id) at construction, and a null
        // owner crashes the per-frame minimap update (CMapLocation::UpdateSpot).
        const CALifeSimulator* ca = ai().get_alife();
        const bool owner_live = ca && ca->objects().object(client_id, true);
        if (marks && !has && owner_live)
        {
            if (CMapLocation* ml = mm.AddMapLocation("green_location", client_id))
                ml->SetHint(xrr_lookup_dummy_name(client_id));
        }
        else if (!marks && has)
        {
            mm.RemoveMapLocation("green_location", client_id);
        }
    }
}

// ── Tick helpers ─────────────────────────────────────────────────────────────

void XrrNetManager::drain_pending_disconnects(lua_State* L)
{
    xr_vector<u32> discs;
    {
        std::lock_guard<std::mutex> lk(m_pending_disc_mutex);
        std::swap(discs, m_pending_disconnects);
    }
    for (u32 conn_raw : discs)
    {
        const HSteamNetConnection conn = static_cast<HSteamNetConnection>(conn_raw);

        // conn→netid resolved HERE (main thread) — the GNS callback stashes only
        // the raw handle because m_players is main-thread state.
        const u64 netid = m_players.netid_by_conn(conn);

        // A CLIENT_READY deferred during the settle window must not replay after
        // its sender disconnected — it would re-insert the departed netid into
        // m_ready_peers and silently skip the peer's real rejoin bulk.
        m_deferred_client_ready.erase(
            std::remove_if(m_deferred_client_ready.begin(), m_deferred_client_ready.end(),
                           [conn](const XrrRawMessage& m) { return m.sender == conn; }),
            m_deferred_client_ready.end());

        if (netid == 0)
        {
            // Conn dropped before HELLO registered it — nothing else to clean up.
            Msg("[xrRazom] Peer disconnected: conn=%u (unregistered)", conn_raw);
            continue;
        }
        Msg("[xrRazom] Peer disconnected: netid=%llu", netid);

        xr_string nick = m_players.peer_nickname(netid);

        // A peer that drops mid-dialog never sends NPC_UNLOCK. Releasing the lock
        // map alone leaves the NPC talk/trade-disabled and busy on the host and on
        // every remaining peer's mirror — permanently un-talkable. Capture the
        // NPCs this peer held so we can finish the unlock below.
        xr_vector<u32> released_locks = xrr_npc_lock_release_all(conn);

        release_peer_proxy(netid);
        m_ai_broadcast.prune_peer(netid);   // drop this peer's per-entity AI baselines
        XrrSquadSync::on_peer_disconnected(netid);  // forget squad bulk-sent tick (fresh full snapshot on reconnect)
        m_peer_db.mark_disconnected(nick.c_str());
        clear_client_ready_redirects(netid);
        xrr::idspace::host_free_lease(netid);   // return the leaver's ID lease
        xrr_drop_gear_reservations(netid);      // gear ids minted for a join that never landed
        xrr_trade_forget_peer(conn);            // trader-stock recipients (connection handles recycle)
        m_players.remove_peer(netid);

        // remove_peer above dropped the leaver from the registry, so this only
        // re-enables talk on the host copy and notifies the peers that remain.
        for (u32 npc_host_id : released_locks)
            xrr_host_force_unlock_npc(npc_host_id);
        if (L)
        {
            xrr_lua_push_u64_str(L, netid);   // steam64 → string (precision)
            lua_pushstring(L, nick.c_str());
            xrr_lua_call_safe(L, "OnPlayerDisconnected", 2);
        }
    }
}

// Accept incoming conns queued by the GNS callback. Main thread only —
// m_poll_group and m_is_host are safe to read here (see on_connection_changed).
void XrrNetManager::drain_pending_accepts()
{
    xr_vector<u32> accepts;
    {
        std::lock_guard<std::mutex> lk(m_pending_disc_mutex);
        std::swap(accepts, m_pending_accepts);
    }
    for (u32 conn_raw : accepts)
    {
        const HSteamNetConnection conn = static_cast<HSteamNetConnection>(conn_raw);
        if (!m_is_host)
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

void XrrNetManager::pull_inbound_messages()
{
    // Server side — all clients via poll group.
    if (m_poll_group != k_HSteamNetPollGroup_Invalid)
    {
        SteamNetworkingMessage_t* msgs[64];
        int n = SteamNetworkingSockets()->ReceiveMessagesOnPollGroup(m_poll_group, msgs, 64);
        for (int i = 0; i < n; ++i)
        {
            auto* msg = msgs[i];
            if (msg->m_cbSize > 0)
            {
                const u8 type_byte = *static_cast<const u8*>(msg->m_pData);
                if (static_cast<XrrMsgType>(type_byte) == XrrMsgType::HELLO)
                {
                    const auto* p = static_cast<const u8*>(msg->m_pData);
                    xr_vector<u8> raw;
                    raw.assign(p, p + msg->m_cbSize);
                    xrr_on_hello_received(m_L, msg->m_conn, raw, *this);
                }
                else
                    m_rpc.enqueue(msg->m_conn, msg->m_pData, static_cast<u32>(msg->m_cbSize));
            }
            msg->Release();
        }
    }

    // Client side — drain fully so join sentinels aren't stuck behind a backlog.
    if (m_client.is_connected())
    {
        for (;;)
        {
            SteamNetworkingMessage_t* msgs[64];
            int n = SteamNetworkingSockets()->ReceiveMessagesOnConnection(
                m_client.connection(), msgs, 64);
            for (int i = 0; i < n; ++i)
            {
                // HELLO_MODS_DIFF is handled inline like the host handles HELLO:
                // it precedes a rejection close, so queueing it would leave it
                // for the end_session flush instead of the log.
                if (msgs[i]->m_cbSize > 0 &&
                    static_cast<XrrMsgType>(*static_cast<const u8*>(msgs[i]->m_pData)) ==
                        XrrMsgType::HELLO_MODS_DIFF)
                {
                    const auto* p = static_cast<const u8*>(msgs[i]->m_pData);
                    xr_vector<u8> raw;
                    raw.assign(p, p + msgs[i]->m_cbSize);
                    xrr_on_mods_diff_received(raw);
                }
                else
                    m_rpc.enqueue(msgs[i]->m_conn,
                                  msgs[i]->m_pData,
                                  static_cast<u32>(msgs[i]->m_cbSize));
                msgs[i]->Release();
            }
            if (n < 64) break;
        }
    }
}

// The mods-diff report races the close event: the host flushes it right before
// CloseConnection, so it usually sits undrained in the dead connection's queue
// when session-lost fires — end_session's teardown would discard it otherwise.
// Pull the remnant, then free the half-closed connection GNS still tracks.
void XrrNetManager::drain_lost_connection()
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
            if (msgs[i]->m_cbSize > 0 &&
                static_cast<XrrMsgType>(*static_cast<const u8*>(msgs[i]->m_pData)) ==
                    XrrMsgType::HELLO_MODS_DIFF)
            {
                const auto* p = static_cast<const u8*>(msgs[i]->m_pData);
                xr_vector<u8> raw;
                raw.assign(p, p + msgs[i]->m_cbSize);
                xrr_on_mods_diff_received(raw);
            }
            msgs[i]->Release();
        }
    }
    SteamNetworkingSockets()->CloseConnection(conn, 0, nullptr, false);
}

// ── Tick ──────────────────────────────────────────────────────────────────────

void XrrNetManager::refresh_sched_peer_views()
{
    m_sched_peer_views.clear();
    for (u32 hid : player_dummy_host_ids())
    {
        CObject* dummy = Level().Objects.net_Find(static_cast<u16>(hid));
        if (!dummy) continue;

        PeerView v;
        v.pos = dummy->Position();
        // Body facing flattened to the XZ plane — a stand-in for the peer's camera
        // yaw (first-person body tracks the camera horizontally). Drives the crow
        // view-wedge only; degenerate facing leaves fwd zero and the crow side
        // falls back to an omnidirectional sphere.
        Fvector dir = dummy->Direction();
        dir.y = 0.f;
        const float m = dir.magnitude();
        if (m > EPS_S) dir.div(m); else dir.set(0.f, 0.f, 0.f);
        v.fwd = dir;

        // Scoped/ADS/glassing peer → host extends the crow bubble down its sightline
        // (xrr_peer_wants_crow_id) so distant scoped targets are simulated per-frame.
        v.scoped = xrr_dummy_is_scoped(dummy);
        v.hid    = hid;   // stable per-peer key for the occlusion cache

        m_sched_peer_views.push_back(v);
    }
}

void XrrNetManager::queue_join_notice(pcstr nick, pcstr stage, pcstr arg)
{
    PendingJoinNotice n;
    n.nick  = nick  ? nick  : "";
    n.stage = stage ? stage : "";
    n.arg   = arg   ? arg   : "";
    m_pending_join_notices.push_back(std::move(n));
}

bool XrrNetManager::any_peer_in_flight(xr_string& out_nick) const
{
    for (const XrrPlayerManager::PeerInfo& p : m_players.peers())
    {
        const PeerPlayerData* pd = m_peer_db.find(p.nickname.c_str());
        if (!pd || !pd->has_character) continue;
        if (m_players.is_ready(p.netid)) continue;
        out_nick = p.nickname;
        return true;
    }
    return false;
}

u8 XrrNetManager::client_ready_redirects(u64 netid) const
{
    auto it = m_client_ready_redirects.find(netid);
    return it == m_client_ready_redirects.end() ? u8(0) : it->second;
}

void XrrNetManager::note_client_ready_redirect(u64 netid)
{
    u8& n = m_client_ready_redirects[netid];
    if (n < 0xFF) ++n;
}

void XrrNetManager::clear_client_ready_redirects(u64 netid)
{
    m_client_ready_redirects.erase(netid);
}

// ── Hold shroud ──────────────────────────────────────────────────────────────
// Without it, the peer's extended load-screen hold leaves the player a live
// agent in a world they can't see (input reaches the actor, hazards hurt it).
// Vanilla's prompt sequencer owns input via IR_Capture; this extends that across the hold.

extern bool g_bDisableAllInput;   // Level_input.cpp — the flag behind level.disable_input()

void XrrNetManager::shroud_reconcile()
{
    if (!m_is_host && m_pending_world_sync)
    {
        // Re-asserted every tick rather than once: the engine restores master
        // volume when precache ends (device.cpp) and a load-time script may call
        // show_indicators(), both of them inside our window.
        ::Sound->set_master_volume(0.f);
        g_bDisableAllInput = true;
        psActorFlags.set(AF_GODMODE_RT, TRUE);
        if (!m_shroud_on)
        {
            m_shroud_on = true;
            Msg("[xrRazom] hold shroud ON — input locked, god RT set, sound muted");
        }
        return;
    }
    if (m_shroud_on)
        shroud_release("flag cleared");
}

void XrrNetManager::shroud_release(pcstr reason)
{
    if (!m_shroud_on) return;
    m_shroud_on = false;
    ::Sound->set_master_volume(1.f);
    g_bDisableAllInput = false;
    // Unconditional clear, exactly as show_indicators() does at the equivalent
    // hand-over moment. Only AF_GODMODE_RT is ours — the user's g_god bit
    // (AF_GODMODE) is never touched.
    psActorFlags.set(AF_GODMODE_RT, FALSE);
    Msg("[xrRazom] hold shroud OFF (%s)", reason);
}

void XrrNetManager::update(lua_State* L)
{
    // Called from every CActor::UpdateCL (host actor and each peer avatar) via
    // xrr_tick; the first call per frame wins and the guard makes the rest
    // no-ops, so every cadence below runs at its designed per-frame rate.
    if (m_last_update_frame == Device.dwFrame)
        return;
    m_last_update_frame = Device.dwFrame;

    // Perf probe: off (default) it is a single cvar compare + return, so the
    // SP path is byte-identical. dwFrame keys the frame boundary — robust to
    // update() being skipped on paused frames.
    xrr_probe_frame();

    // Refreshed, not set once: CScriptStorage::reinit() closes and re-creates the
    // VM on every new game and load, so a cached pointer from an earlier world is
    // a dangling one. Both tick paths hand in the live state every frame.
    if (L) m_L = L;

    drain_pending_accepts();
    drain_pending_disconnects(L);

    // Drain Steam-triggered join (cold-start +connect or overlay click). The manual
    // join box is direct-IP only now, so overlay joins go straight to join_host
    // (SteamID P2P) rather than through connect(pcstr) — connect() no longer carries
    // a SteamID branch.
    if (u64 sid = m_pending_join_steam64.exchange(0, std::memory_order_relaxed))
    {
        if (m_is_host || m_client.is_connected())
        {
            Msg("[xrRazom] Steam join ignored: session already active (steam64=%llu)", sid);
        }
        else
        {
            Msg("[xrRazom] Steam overlay join → join_host(steam64=%llu)", sid);
            join_host(sid);
            // Mirror connect()'s post-step: raise the "Connecting..." dialog signal
            // that main_menu:Update polls.
            if (m_client.is_connected())
                m_pending_show_connecting = true;
        }
    }

    // L check FIRST — exchanging before it consumed the flag on L==nullptr ticks
    // and the OnConnected notification was silently lost.
    if (L && m_pending_client_connected.exchange(false))
    {
        lua_pushboolean(L, false);
        xrr_lua_call_safe(L, "OnConnected", 1);
    }

    if (m_pending_session_reset.exchange(false))
    {
        end_session();
        return;
    }

    if (m_pending_session_lost.exchange(false))
    {
        bool was_connecting = !m_is_host && !m_game_loaded;
        xr_string close_reason(m_pending_close_reason);
        m_pending_close_reason[0] = 0;

        Msg("[xrRazom] session lost — running end_session on main thread (reason: %s)", close_reason.c_str());
        end_session();

        // Surface the close reason at the main menu. While connecting, m_L is
        // still null (menu drives us via tick(), not update(L)) so OnSessionLost
        // never fires — the connect watchdog in xrr_menu's Update reads
        // m_pending_error instead; mid-game loss keeps the generic message.
        if (was_connecting)
        {
            if (!close_reason.empty())
                m_pending_error = close_reason;
        }
        else
            m_pending_error = "ui_xrr_connection_lost";  // token — translated at display (menu)

        if (m_L)
        {
            lua_pushstring(m_L, close_reason.c_str());
            xrr_lua_call_safe(m_L, "OnSessionLost", 1);
        }
        return;
    }

    xrr_probe_zone_begin(XPZ_DISPATCH);
    pull_inbound_messages();
    m_rpc.dispatch_pending_join(L);
    xrr_probe_zone_end(XPZ_DISPATCH);

    // Hold shroud. Deliberately ABOVE the game_live gate below: its whole window
    // is the load screen, where m_game_loaded is still false.
    shroud_reconcile();

    // Peer-side dispatch gate (m_game_loaded) is Lua-driven: flipped from
    // xrr_callbacks.actor_on_first_update, deliberately following the binder
    // alive rather than racing ahead from C++ — opening early (on bReady) ran
    // Phase B during actor load and left the binder un-scheduled (consume lock).

    // Host auto-start runs off the engine tick, not Lua's actor_on_first_update
    // (skippable by a load race). m_host_auto_attempted is a once-per-world-entry
    // decision window, re-armed only on a fresh net_Spawn — never in end_session,
    // or a mid-game disconnect would make the peer auto-host against its own reconnect.
    if (!m_host_auto_attempted
        && g_pGameLevel && g_pGameLevel->bReady && Actor()
        && 0 != xr_strcmp("fake_start", Level().name().c_str()))
    {
        m_host_auto_attempted = true;   // decision window for this world-entry consumed
        if (xrr_setting(XRR_SET_HOST_SESSION) && !m_is_host && !m_client.is_connected())
        {
            int mode = start_host_auto(u16(g_xrr_host_lan_port),
                                       xrr_setting(XRR_SET_HOST_STEAM));
            if (L)
            {
                lua_pushinteger(L, mode);
                lua_pushinteger(L, g_xrr_host_lan_port);
                xrr_lua_call_safe(L, "OnHostAutoStarted", 2);
            }
        }
    }

    // In-session tick gate: m_game_loaded alone isn't enough — a same-level
    // reload's late actor_on_first_update can re-raise it after OnLoadLevel tore
    // the level down, so gates below must also see a live level or dereference a
    // dead Level()/Actor(). Read-side only — flag stays raised for QuickLoad-reconnect.
    const bool game_live = m_game_loaded && g_pGameLevel;

    if (game_live)
    {
        // A co-op rejoin boot completed. Landing in fake_start with no session
        // means end_session ran mid-build (took pending_join with it) so the
        // actor's level override never happened. fake_start is also a normal
        // vanilla transient, hence gating on the latch, not the level name.
        if (!m_is_host && m_coop_boot_latch)
        {
            m_coop_boot_latch = false;
            if (!m_client.is_connected()
                && 0 == xr_strcmp("fake_start", Level().name().c_str()))
            {
                Msg("! [xrRazom] co-op rejoin boot finished in fake_start with no session — "
                    "the session died mid-load; returning to the main menu");
                if (L) xrr_lua_call_safe(L, "OnCoopBootLost", 0);
            }
        }

        // Host post-transition settle: replay CLIENT_READY packets that were held
        // while the freshly-loaded level placed its entities (see dispatch_typed).
        // dwTimeGlobal only advances per-frame, so this drains on a later frame
        // once the window has elapsed — never the same frame they were deferred.
        if (!m_deferred_client_ready.empty() && !host_broadcast_settling())
        {
            xr_vector<XrrRawMessage> pending;
            pending.swap(m_deferred_client_ready);
            Msg("[xrRazom] HOST: replaying %u deferred CLIENT_READY (settle elapsed)",
                (u32)pending.size());
            for (auto& msg : pending)
            {
                // Skip senders that dropped while deferred — replaying would
                // re-insert the departed netid into m_ready_peers and silently
                // skip the peer's real rejoin bulk (empty-world rejoin).
                if (m_players.netid_by_conn(msg.sender) == 0)
                {
                    Msg("[xrRazom] HOST: dropping deferred CLIENT_READY from stale conn=%u",
                        (u32)msg.sender);
                    continue;
                }
                m_rpc.dispatch_one(L, msg.sender, msg.data);
            }
        }

        // Peer: LOAD_LEVELs held across the world build (see dispatch_typed).
        // Only the newest authoritative one replays — earlier entries describe
        // levels the host already left. SAVE_LOAD wins over a later transition
        // (it alone carries the save's full inventory); CLIENT_READY's level check redirects if stale.
        if (L && !m_deferred_load_level.empty())
        {
            xr_vector<XrrRawMessage> pending;
            pending.swap(m_deferred_load_level);

            size_t pick = pending.size() - 1;
            for (size_t i = pending.size(); i-- > 0; )
            {
                u8 kind = XRR_LOAD_TRANSITION;
                if (xrr_peek_load_level_kind(pending[i].data, kind)
                    && kind == XRR_LOAD_SAVE_LOAD)
                {
                    pick = i;
                    break;
                }
            }
            Msg("[xrRazom] replaying deferred LOAD_LEVEL #%u of %u (world live) — "
                "%u superseded entries dropped",
                (u32)pick + 1, (u32)pending.size(), (u32)(pending.size() - 1));
            m_rpc.dispatch_one(L, pending[pick].sender, pending[pick].data);
        }

        if (L && !m_pending_join_notices.empty())
        {
            xr_vector<PendingJoinNotice> notices;
            notices.swap(m_pending_join_notices);
            for (const PendingJoinNotice& n : notices)
            {
                lua_pushstring(L, n.nick.c_str());
                lua_pushstring(L, n.stage.c_str());
                lua_pushstring(L, n.arg.c_str());
                xrr_lua_call_safe(L, "OnJoinNotice", 3);
            }
        }

        m_pending_restore.tick(xrr_player_sync_state());
        xrr_probe_zone_begin(XPZ_DISPATCH);
        m_rpc.dispatch_pending(L);
        xrr_probe_zone_end(XPZ_DISPATCH);
        xrr_probe_zone_begin(XPZ_DRAINS);
        m_mirrors.drain_pending_mirror_spawns(
            m_online_bulk.inbound_source_netid(),
            [this](u64 n, u32 h, u16 c) { register_player_dummy(n, h, c); });
        m_mirrors.drain_pending_mirror_setups();
        // Before slot activations: a weapon-change that resolves here equips via
        // ensure_weapon, which queues the slot activation picked up just below.
        m_mirrors.drain_pending_weapon_changes();
        m_mirrors.drain_pending_slot_activations();
        m_mirrors.drain_pending_torch_switches();
        m_mirrors.drain_pending_grenades();
        m_npc_inv_queue.drain(m_mirrors);
        xrr_probe_zone_end(XPZ_DRAINS);
        xrr_probe_zone_begin(XPZ_POLLS);
        // Peerless-host gate: a solo player with MCM auto-host on is
        // "in session" from world entry — don't run the equipment poll for
        // receivers that don't exist. Join re-seeds via send_full/send_equipped.
        if (!m_is_host || !m_players.peers().empty())
            xrr_player_sync_poll_equipped(this);
        xrr_player_quickslots_poll(this);
        xrr_peer_progress_poll(this);
        xrr_tick_gravi_waves();
        xrr_tick_container_refresh();
        xrr_tick_intent_takes();       // flush the frame-coalesced TAKE batches
        xrr_tick_deferred_box_send();
        xrr_tick_pending_box_loot();
        xrr_tick_deferred_corpse_broadcast();
        xrr_tick_deferred_npc_snapshots();
        xrr_tick_pending_news();
        xrr_disguise_host_tick();
        xrr_relation_sync_flush_tick();
        xrr_peer_progress_delta_tick();
        xrr_tick_pending_item_props();
        xrr_tick_possession();      // death-settlement drain (one-frame deferred)
        xrr_world_items_update();
        xrr_npc_lock_tick();
        xrr_trade_lock_tick();
        xrr_tick_trade_open();
        xrr_tick_restock_diffs();
        xrr_wounded_frame(L);   // rescuer target detection + hold-to-rescue progress
        xrr_peer_pstor_tick(this, L);   // peer: 5 s own-pstor diff reporter
        xrr_peer_mdata_tick(this, L);   // peer: 5 s m_data key-rotation reporter
        xrr_world_mdata_tick(this, L);  // host: 5 s world m_data key-rotation
        xrr_probe_zone_end(XPZ_POLLS);
    }

    // Refresh the per-frame peer-proxy view cache (position+facing) feeding the
    // scheduler's peer-aware hooks (AI-think bubble, UpdateCL crow wedge).
    // Deliberately independent of the broadcast settle gate — NPC scheduling must
    // track peers mid-transition. One pass here, not per-call AlwaysTheCrow math.
    if (m_is_host && game_live && !m_players.peers().empty())
    {
        xrr_probe_zone_begin(XPZ_CROW);
        refresh_sched_peer_views();
        xrr_crow_set_rebuild();
        xrr_probe_zone_end(XPZ_CROW);
    }
    else
    {
        m_sched_peer_views.clear();
        xrr_crow_set_clear();
    }

    // Host AI/physics/artifact broadcast — gated by the post-transition settle so
    // the host doesn't snapshot entities mid-placement on a fresh level and race
    // its own engine. m_broadcast_resume_at is 0 outside transitions (gate always
    // open) and in the past once the settle elapsed (gate re-opens permanently).
    if (m_is_host && game_live && !m_players.peers().empty()
        && Device.dwTimeGlobal >= m_broadcast_resume_at)
    {
        xrr_probe_zone_begin(XPZ_BROADCAST);
        m_ai_broadcast.on_host_tick(Device.dwTimeDelta, this);
        m_phys_broadcast.on_host_tick(Device.dwTimeDelta, this);
        m_corpse_broadcast.on_host_tick(Device.dwTimeDelta, this);
        xrr_artifact_pos_host_tick(Device.dwTimeDelta, this);
        xrr_heli_host_tick(Device.dwTimeDelta, this);
        xrr_probe_zone_end(XPZ_BROADCAST);
    }

    // NPC shot replication drains every tick, outside the broadcast settle gate:
    // it's a reliable discrete-event channel (not the throttled state stream), so
    // it must not stall through a transition and dump a backlog when the gate
    // reopens. Mirrors not yet spawned resolve to no client and are skipped.
    if (m_is_host && game_live && !m_players.peers().empty())
    {
        xrr_probe_zone_begin(XPZ_PLAYER_SYNC);
        // Flushed here so the batch picks up this tick's on_host_tick rising edges
        // plus any engine-chokepoint falling edges queued earlier in the frame.
        // BEFORE the shells, not after: a same-tick draw-and-fire must arrive in
        // that order, or the peer fires the first shots from the old weapon.
        m_ai_broadcast.flush_edges(this);
        m_ai_broadcast.flush_npc_shots(this);
        xrr_probe_zone_end(XPZ_PLAYER_SYNC);
    }

    if (!m_is_host && game_live && m_client.is_connected())
    {
        xrr_probe_zone_begin(XPZ_PLAYER_SYNC);
        m_phys_broadcast.on_peer_tick(Device.dwTimeDelta, this);
        xrr_probe_zone_end(XPZ_PLAYER_SYNC);
    }

    // m_data surrogate: fire the stashed load_state blob once the join bulk has
    // landed and the actor's first update has run (same world-ready pair as the
    // kill seam below). Firing it during Phase A would run every mod's
    // load_state against a half-built world. One-shot — flag consumed inside.
    if (!m_is_host && game_live && !m_pending_world_sync)
        xrr_peer_mdata_fire_if_ready(this, L);

    // Join-into-death kill seam: the actor spawns ALIVE despite 0 stored health
    // (a dead world-create hangs the load screen); killing it here, not at spawn,
    // lets shedule_Update run the ordinary Die() path. Must run BEFORE the
    // PLAYER_STATE tick (last_alive) or PLAYER_DIED never edges — standing avatar.
    if (m_join_died && !m_is_host && game_live && !m_pending_world_sync
        && xrr_player_sync_state().last_alive)
    {
        CActor* actor = Actor();
        if (actor && actor->g_Alive())
        {
            m_join_died = false;
            actor->SetfHealth(0.f);
            Msg("[xrRazom] joined dead — actor killed at world-live; "
                "engine death sequence takes over");
        }
    }

    // PLAYER_STATE: suppressed on the peer while the load-screen hold is armed —
    // the sim runs behind it (bulk applies) but the actor isn't truly live yet,
    // so streaming position would show the peer before the world is placed.
    // Skipped hosting with zero peers: a later joiner learns alive/dead from the snapshot.
    if (game_live && !m_pending_world_sync
        && (m_is_host ? !m_players.peers().empty() : m_client.is_connected()))
    {
        xrr_probe_zone_begin(XPZ_PLAYER_SYNC);
        xrr_player_sync_tick(this);
        xrr_probe_zone_end(XPZ_PLAYER_SYNC);
    }

    // Actor per-shell fire flush — every tick (full rate, not ~17Hz PLAYER_STATE):
    // discrete shells must reach proxies promptly. Reliable + coalesced, counterpart
    // to flush_npc_shots. NOT peer-gated on the host: skipping while peerless would
    // bank shells and burst-replay them on the first peer's join — leave it.
    if (game_live && (m_is_host || m_client.is_connected()))
    {
        xrr_probe_zone_begin(XPZ_PLAYER_SYNC);
        flush_actor_shots();
        xrr_probe_zone_end(XPZ_PLAYER_SYNC);
    }

    // Parts resync drains on BOTH sides — host states repairs downward via
    // ITEM_STATE just as a peer reports upward; undrained it fills with entries
    // nothing consumes. Peerless still drains (no-op fanout) so nothing banks up
    // for the first join. Inventory tick stays peer-only.
    if (game_live && (m_is_host || m_client.is_connected()))
    {
        xrr_probe_zone_begin(XPZ_PLAYER_SYNC);
        if (!m_is_host)
            xrr_player_inventory_tick(this);
        xrr_tick_pending_parts_resync();
        xrr_probe_zone_end(XPZ_PLAYER_SYNC);
    }

    XrrPdaSync::update();
    // The 2 s host_scan walks the whole a-life registry — bracketed so the
    // next capture sizes it before any amortization work.
    xrr_probe_zone_begin(XPZ_SQUAD);
    XrrSquadSync::update();
    xrr_probe_zone_end(XPZ_SQUAD);

    update_connection_health();

    if (is_session_active())
    {
        // Sampled only on the tick the line is about to be emitted: the walk is
        // O(mirrors) with a net_Find each, not something to run every frame.
        if (Device.dwTimeGlobal >= xrr_stats().next_log_ms)
            m_mirrors.sample_stats();
        xrr_stats_maybe_log(Device.dwTimeGlobal);
    }

    bool has_peers = !m_players.peers().empty();
    if (m_is_host && !m_had_peers && has_peers)
        xrr_net_unpause_for_multiplayer();
    m_had_peers = has_peers;
}

// ~1 Hz: gather the connections this process owns and drive the local
// connection-health indicator (reuses vanilla max_ping_warn_*). Peer watches its
// single host link; host watches every peer link and shows the worst. Local-only
// — no wire traffic. When no session is active, clear so nothing lingers.
void XrrNetManager::update_connection_health()
{
    if (!xrr::nethealth::try_consume_window(Device.dwTimeGlobal)) return;

    xr_vector<xrr::nethealth::WatchedConn> conns;
    // Only watch links during a loaded session: inbound-silence assumes the
    // remote streams continuously (player state/AI bulk), true only in-game —
    // join/load has legitimate quiet gaps. Level check covers the same-level
    // reload window (m_game_loaded stays raised at the menu, see game_live).
    if (!m_game_loaded || !g_pGameLevel)
    {
        xrr::nethealth::evaluate(conns);  // empty → clears state + indicator
        return;
    }
    if (m_is_host)
    {
        // Labelled per peer so the on-screen line names the affected player.
        // Only watches peers past the join bundle (is_ready): before CLIENT_READY
        // the link legitimately carries only keepalives, which would trip the
        // recv-silence stall; is_ready also clears on reconnect/level change.
        for (const auto& p : m_players.peers())
            if (p.conn != k_HSteamNetConnection_Invalid && m_players.is_ready(p.netid))
                conns.push_back({ p.conn, p.nickname.c_str() });
    }
    else if (m_client.is_connected())
    {
        // Unlabelled: the peer's one link is always "my connection to the host".
        conns.push_back({ m_client.connection(), nullptr });
    }

    xrr::nethealth::evaluate(conns);  // empty → clears the indicator
}

void XrrNetManager::tick()
{
    lua_State* L = ai().script_engine().lua();
    if (L) update(L);
}

// ── Player dummy NPC management ───────────────────────────────────────────────

void XrrNetManager::register_player_dummy(u64 peer_netid, u32 host_id, u16 client_id)
{
    m_dummies.add(peer_netid, host_id, client_id);

    // Player dummies are mirror-registry members for AI suppression / NET interp.
    // release_player_dummy is the teardown on both sides: host from the disconnect,
    // peer from the ENTITY_RELEASED it broadcasts.
    m_mirrors.add(client_id);

    // Guard the marker on owner existence — see set_draw_player_marks. The proxy
    // se_object is normally live here (the mirror spawn that triggered this drain
    // just created it), but a deferred/failed spawn would otherwise leave an
    // ownerless green_location that null-derefs in CMapLocation::UpdateSpot.
    if (g_pGameLevel && m_show_marks)
    {
        const CALifeSimulator* ca = ai().get_alife();
        if (ca && ca->objects().object(client_id, true))
            if (CMapLocation* ml = Level().MapManager().AddMapLocation("green_location", client_id))
                ml->SetHint(xrr_lookup_dummy_name(client_id));
    }

    Msg("[xrRazom][player-sync] register dummy peer=%llu host=%u client=%u", peer_netid, host_id, client_id);
}

void XrrNetManager::release_player_dummy(u64 peer_netid)
{
    RemovedDummy r = m_dummies.remove(peer_netid);

    if (r.client_id != u16(-1))
    {
        m_mirrors.remove(r.client_id);
        if (g_pGameLevel)
            Level().MapManager().RemoveMapLocation("green_location", r.client_id);
        m_mirrors.release_detector(r.client_id);
    }

    // A disconnected player can't stay marked "needs rescue".
    xrr_wounded_on_peer_left(peer_netid);

    Msg("[xrRazom][player-sync] release dummy peer=%llu", peer_netid);
}

bool XrrNetManager::any_peer_proxy_beyond(float radius) const
{
    if (!g_pGameLevel) return false;
    CObject* actor = Level().CurrentEntity();
    if (!actor) return false;

    // Iterate client_ids (the registry's local-id index) — works on both host
    // and peer. host_ids would carry the host's local IDs, which on peer side
    // are not findable via Level().Objects.net_Find (the peer spawns its own
    // mirror entity with a separate local ID).
    const float r_sq = radius * radius;
    for (u16 cid : m_dummies.client_ids())
    {
        CObject* proxy = Level().Objects.net_Find(cid);
        if (!proxy) continue;
        if (actor->Position().distance_to_sqr(proxy->Position()) > r_sq)
            return true;
    }
    return false;
}

void XrrNetManager::send_to_host_unreliable(XrrMsgType type, const xr_vector<u8>& payload)
{
    if (!m_client.is_connected()) return;

    xr_vector<u8> pkt;
    pkt.push_back(static_cast<u8>(type));
    pkt.insert(pkt.end(), payload.begin(), payload.end());

    SteamNetworkingSockets()->SendMessageToConnection(
        m_client.connection(),
        pkt.data(), pkt.size(),
        k_nSteamNetworkingSend_Unreliable,
        nullptr);
}

void XrrNetManager::send_to_host_reliable(XrrMsgType type, const xr_vector<u8>& payload)
{
    if (!m_client.is_connected()) return;

    xr_vector<u8> pkt;
    pkt.push_back(static_cast<u8>(type));
    pkt.insert(pkt.end(), payload.begin(), payload.end());

    // Loud on failure — same contract as XrrRpcDispatcher::send_reliable.
    const EResult res = SteamNetworkingSockets()->SendMessageToConnection(
        m_client.connection(),
        pkt.data(), pkt.size(),
        k_nSteamNetworkingSend_Reliable,
        nullptr);
    if (res != k_EResultOK)
        Msg("![xrRazom][RPC] RELIABLE SEND FAILED type=0x%02X (%u bytes) res=%d — host will desync",
            (u32)static_cast<u8>(type), (u32)pkt.size(), (int)res);
}

void XrrNetManager::relay_player_state_to_all_except(HSteamNetConnection exclude, const xr_vector<u8>& full_raw_packet)
{
    for (const auto& peer : m_players.peers())
    {
        if (peer.conn == exclude) continue;
        SteamNetworkingSockets()->SendMessageToConnection(
            peer.conn,
            full_raw_packet.data(), full_raw_packet.size(),
            k_nSteamNetworkingSend_Unreliable,
            nullptr);
    }
}

void XrrNetManager::relay_raw_reliable_except(HSteamNetConnection exclude, const xr_vector<u8>& full_raw_packet)
{
    for (const auto& peer : m_players.peers())
    {
        if (peer.conn == exclude) continue;
        // Loud on failure — same contract as XrrRpcDispatcher::send_reliable.
        const EResult res = SteamNetworkingSockets()->SendMessageToConnection(
            peer.conn,
            full_raw_packet.data(), full_raw_packet.size(),
            k_nSteamNetworkingSend_Reliable,
            nullptr);
        if (res != k_EResultOK && !full_raw_packet.empty())
            Msg("![xrRazom][RPC] RELIABLE RELAY FAILED type=0x%02X (%u bytes) res=%d — peer will desync",
                (u32)full_raw_packet[0], (u32)full_raw_packet.size(), (int)res);
    }
}

void XrrNetManager::send_rpc_all_except(HSteamNetConnection exclude, XrrMsgType type, const xr_vector<u8>& payload)
{
    // is_ready as well as the exclude: a peer still inside its join handshake
    // must not receive deltas ahead of its own bulk snapshot (see the gate in
    // xrr_broadcast_container_snapshot). It gets the authoritative state from
    // sync_join_all instead. Matches send_rpc_all / send_rpc_all_unreliable.
    const auto& conns = ready_conns(exclude);
    if (conns.empty()) return;
    m_rpc.broadcast_reliable(conns, type, payload);
}

bool XrrNetManager::is_join_complete() const noexcept
{
    if (!is_session_active()) return true;  // solo: no gate
    if (m_is_host)            return true;  // host: no bulk to wait for
    return m_join_complete;
}

// ── Hosting / joining ─────────────────────────────────────────────────────────

// Alt-tab safety: without g_always_active the engine pauses on focus loss
// (device.cpp OnWM_Activate), freezing an alt-tabbed host/peer's side of the
// session. Forced on for the session, restored in end_session. No effect in
// exclusive fullscreen (g_screenmode == 2) — an engine limitation, not ours.
static bool s_xrr_always_active_forced = false;
static BOOL s_xrr_always_active_prev   = FALSE;

static void xrr_force_always_active()
{
    if (s_xrr_always_active_forced) return;
    s_xrr_always_active_prev   = psDeviceFlags2.test(rsAlwaysActive);
    s_xrr_always_active_forced = true;
    if (!s_xrr_always_active_prev)
    {
        psDeviceFlags2.set(rsAlwaysActive, TRUE);
        Msg("[xrRazom] g_always_active forced on for the co-op session");
    }
}

static void xrr_restore_always_active()
{
    if (!s_xrr_always_active_forced) return;
    s_xrr_always_active_forced = false;
    psDeviceFlags2.set(rsAlwaysActive, s_xrr_always_active_prev);
}

void XrrNetManager::start_host(u16 virtual_port)
{
    if (!xrr::transport::has_p2p())
    {
        Msg("![xrRazom] start_host: P2P unavailable in current transport (mode=%d) — use start_host_lan",
            (int)xrr::transport::mode());
        return;
    }
    m_is_host = true;
    m_poll_group = SteamNetworkingSockets()->CreatePollGroup();
    bool listen_ok = m_server.open_listen_socket(virtual_port, &XrrNetManager::s_on_connection_changed);
    Msg("[xrRazom] Listen socket on virtual port %u: %s (handle=%u)",
        virtual_port, listen_ok ? "OK" : "FAILED", (u32)m_server.socket());
    XrrPdaSync::on_session_start(true);
    xrr_force_always_active();
    xrr::idspace::log_high_water("host session start (steam)");

    // PeerDb needs no load here: it follows the world (xrr_on_alife_load seam),
    // and session start/end never touches it — sidecar is the source of truth.

    if (auto* f = SteamFriends())
    {
        char buf[64];
        snprintf(buf, sizeof(buf), "+connect %llu",
                 static_cast<unsigned long long>(get_my_snetid()));
        f->SetRichPresence("status",  "Hosting xrRazom co-op");
        f->SetRichPresence("connect", buf);
    }
}

void XrrNetManager::join_host(u64 host_steam64, u16 virtual_port)
{
    if (!xrr::transport::has_p2p())
    {
        Msg("![xrRazom] join_host: P2P unavailable in current transport (mode=%d) — use join_host_lan",
            (int)xrr::transport::mode());
        return;
    }
    m_is_host = false;
    SteamNetworkingIdentity id;
    id.SetSteamID64(host_steam64);
    bool ok = m_client.connect(id, virtual_port, &XrrNetManager::s_on_connection_changed);
    Msg("[xrRazom] Connecting to host steam64=%llu port=%u: %s (handle=%u)",
        host_steam64, virtual_port, ok ? "OK" : "FAILED", m_client.connection());
    XrrPdaSync::on_session_start(false);
    xrr_force_always_active();

    if (auto* f = SteamFriends())
        f->SetRichPresence("status", "In an xrRazom co-op session");
}

void XrrNetManager::start_host_lan(u16 port)
{
    if (xrr::transport::mode() == xrr::transport::Mode::None)
    {
        Msg("![xrRazom] start_host_lan: no transport available — co-op disabled this run");
        return;
    }
    m_is_host = true;
    m_is_lan  = true;
    m_poll_group = SteamNetworkingSockets()->CreatePollGroup();
    bool ok = m_server.open_listen_socket_ip(port, &XrrNetManager::s_on_connection_changed);
    Msg("[xrRazom] LAN listen socket on port %u: %s (handle=%u)",
        port, ok ? "OK" : "FAILED", m_server.socket());
    XrrPdaSync::on_session_start(true);
    xrr_force_always_active();
    xrr::idspace::log_high_water("host session start (lan)");

    // PeerDb: loaded by the xrr_on_alife_load world seam — see start_host note.

    // LAN endpoints aren't routable through Steam overlay → no "connect" key.
    if (auto* f = SteamFriends())
        f->SetRichPresence("status", "Hosting xrRazom (LAN)");
}

void XrrNetManager::join_host_lan(pcstr addr_port)
{
    if (xrr::transport::mode() == xrr::transport::Mode::None)
    {
        Msg("![xrRazom] join_host_lan: no transport available — co-op disabled this run");
        return;
    }
    m_client.disconnect();
    m_is_host = false;
    m_is_lan  = true;
    bool ok = m_client.connect_ip(addr_port, &XrrNetManager::s_on_connection_changed);
    Msg("[xrRazom] Connecting to LAN host at %s: %s (handle=%u)",
        addr_port, ok ? "OK" : "FAILED", m_client.connection());
    XrrPdaSync::on_session_start(false);
    xrr_force_always_active();

    if (auto* f = SteamFriends())
        f->SetRichPresence("status", "In an xrRazom co-op session (LAN)");
}

int XrrNetManager::start_host_auto(u16 port, bool want_steam)
{
    // want_steam is intent only: Steam P2P hosting needs the Steam transport to
    // actually be up. When Steam isn't running (standalone GNS), fall back to LAN
    // hosting and log once — otherwise start_host(0) silently no-ops on has_p2p()
    // and the host never opens a socket.
    const bool steam_host = want_steam && xrr::transport::has_p2p();
    if (steam_host)
    {
        // Steam P2P uses virtual_port (a Steam-internal logical channel, NOT a
        // UDP port); join_host()'s overlay-join drain connects on virtual_port=0
        // by default and the two MUST match. Passing the LAN port here made the
        // host listen on 27015 while peers targeted 0 — silent timeout, no transport ever selected.
        start_host(0);
    }
    else
    {
        if (want_steam)
            Msg("![xrRazom] Steam host requested but Steam not available — launching LAN host on port %u", port);
        start_host_lan(port);
    }

    lua_State* L = ai().script_engine().lua();
    if (L)
    {
        lua_pushboolean(L, true);
        xrr_lua_call_safe(L, "OnConnected", 1);
    }

    if (!m_is_host) return 0;
    return steam_host ? 2 : 1;
}

void XrrNetManager::end_session()
{
    // A second call with nothing left open would take the peer-only branches with
    // m_is_host already false — wiping the host's authored MCM map — and fire
    // OnSessionEnd twice. Lost-connection salvage still gets through: the GNS
    // callback parks that handle after invalidating the connection.
    if (!is_session_active()
        && m_pending_lost_conn.load(std::memory_order_relaxed) == k_HSteamNetConnection_Invalid)
        return;

    Msg("[xrRazom] end_session: is_host=%d is_lan=%d client_connected=%d",
        m_is_host, m_is_lan, m_client.is_connected());

    // Salvage handshake diagnostics from a remote-closed connection before the
    // teardown below discards the inbound queues. No-op on the host and on
    // locally-initiated disconnects.
    drain_lost_connection();

    // Peer: final own-pstor delta while the link may still be up (clean leave).
    // On a lost link the send is a harmless no-op; a crash loses ≤5 s.
    xrr_peer_pstor_flush(this, m_L, "session end");
    // The m_data surrogate's last full harvest: the registry fire runs at
    // boundaries only — between them the fire-free rotation keeps the host's
    // blob current. Last chance, so a skipped one is an error.
    xrr_peer_mdata_send(this, m_L, "session end", true /* final boundary */);

    // Peer mint census: flush the final segment while the session state is
    // still readable. Dump before the is_session_active flags flip.
    xrr::idspace::dump_mint_stats("session end");
    // A later session in the same world mints its own stand-in.
    drop_host_actor_wire_id("session end");
    // How often did an id-addressed possession intent lose a race? Always
    // logged, zero included.
    xrr_dump_possession_telemetry("session end");

    // Notify connected peers that the session is ending before closing sockets.
    if (m_is_host && !m_players.peers().empty())
    {
        xr_vector<HSteamNetConnection> conns;
        for (const auto& p : m_players.peers())
            conns.push_back(p.conn);
        XrrRpcDispatcher::broadcast_reliable(conns, XrrMsgType::SESSION_RESET, xr_vector<u8>{ 0 });
        Msg("[xrRazom] SESSION_RESET sent to %u peers", (u32)conns.size());
    }

    // Clear Steam rich presence (removes "Join Game" button from friends' UI).
    if (auto* f = SteamFriends())
        f->ClearRichPresence();

    // Notify Lua before tearing down state — lets scripts run cleanup while
    // alife / level objects are still valid.
    if (m_L)
        xrr_lua_call_safe(m_L, "OnSessionEnd", 0);

    // Peer only, while m_is_host is still readable: the received MCM overlay
    // dies with the session, but a HOST's map is its own authored config —
    // clearing it would leave a re-hosted session with nothing to snapshot.
    // A later host-to-peer switch starts empty; peer-to-host is covered by SNAPSHOT replacing it wholesale.
    if (!m_is_host)
        XrrMcmSync::reset();

    // Arm latch + debounce ledger: DLL statics outlive the script VM, so a
    // disconnect mid-travel would otherwise re-arm in the next session.
    xrr_time_authority_reset();

    if (m_is_host)
    {
        for (const auto& p : m_players.peers())
            SteamNetworkingSockets()->CloseConnection(p.conn, 0, "session_end", true);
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

    // Destroy poll group — created on start_host/start_host_lan, never torn down elsewhere.
    if (m_poll_group != k_HSteamNetPollGroup_Invalid)
    {
        SteamNetworkingSockets()->DestroyPollGroup(m_poll_group);
        m_poll_group = k_HSteamNetPollGroup_Invalid;
    }

    // Mirrors/avatar proxies are NOT torn down here: redundant (net_Stop/Unload
    // + on_level_objects_removed handles it a frame later) AND actively wrong —
    // releasing via xrr_release_entity clears m_mirrors immediately while
    // GE_DESTROY lags a frame, un-gating xrr_is_mirror_npc() on live CObjects (CTD).
    xrr_clear_monster_ability_state();
    xrr_restore_always_active();
    clear_pending_join();
    clear_pending_faction();   // else a later SOLO new game inherits the co-op faction
    m_host_eco_tier = 1;       // else the next session's loadout dialog shows this one's tier
    // An unconsumed join-into-death latch must not outlive the session: the peer
    // can disconnect mid-load, before the kill seam ever sees a live world, and
    // the next actor it owns may be a SOLO one.
    m_join_died     = false;
    m_is_host       = false;
    m_is_lan        = false;
    m_game_loaded   = false;
    m_join_complete = false;
    m_had_peers     = false;
    // A rejoin still QUEUED here never issued its boot, so there's no build for
    // the fake_start latch to report on — drop it, or the next solo new game
    // (which legitimately passes through fake_start) reads as a lost session.
    // A rejoin already consumed leaves the latch armed — the case it exists for.
    if (m_pending_auto_rejoin) m_coop_boot_latch = false;
    m_pending_auto_rejoin     = false;  // else host-quit during a queued rejoin boots an unwanted new game
    m_pending_show_connecting = false;
    m_host_directed_level_change = false;  // host-directed transition can't outlive the session
    m_pending_actor_shots = 0;   // drop any un-flushed local-actor shells (ACTOR_SHOTS)
    // Level-transition load-screen hold + host broadcast-settle state.
    // shroud_release reads only m_shroud_on, so its order against the flags below
    // does not matter — but it must run at all: update(), the per-tick reconcile
    // that would otherwise lift it, may never run again for this session.
    shroud_release("session teardown");
    m_pending_world_sync    = false;
    m_join_bulk_received    = false;
    m_fresh_rejoin_in_flight = false;
    m_boot_in_flight        = false;
    m_host_post_transition  = false;
    m_level_change_in_flight = false;
    m_broadcast_resume_at   = 0;
    m_deferred_client_ready.clear();
    // m_coop_boot_latch is dropped above only for a still-queued rejoin; otherwise
    // it survives on purpose — end_session landing mid-boot is exactly what it
    // reports at the first live frame.
    m_deferred_load_level.clear();
    m_client_ready_redirects.clear();
    m_pending_join_notices.clear();
    clear_pending_restore();
    xrr_clear_synced_containers();
    xrr_clear_pending_npc_lock();
    xrr_world_items_clear();   // drops per-session state (engine destroys the entities)
    xrr_world_objects_clear(); // drops world-object accumulator + fixup queue
    xrr_artifact_sync_clear();
    xrr_npc_lock_clear();
    xrr_trade_sync_clear();
    xrr_destroyed_clear();
    xrr_released_statics_clear();               // join-replay list
    xrr::idspace::host_free_all_leases();       // host: return leased IDs
    xrr_drop_all_gear_reservations();           // host: return un-materialized gear IDs
    xrr_possession_clear_pending();             // host: drop deferred drops/materialises/settles
    xrr::idspace::peer_clear_lease_pool("session end");   // peer: drop pool bookkeeping
    xrr::idspace::peer_drop_stashed_lease();    // peer: un-applied LOAD_LEVEL lease
    xrr_peer_drop_static_live_set();            // peer: un-applied LOAD_LEVEL ghost bitset — a
                                                // stale sweep in the next SOLO world deletes
                                                // saveable objects and the autosave keeps the loss
    xrr::worldseed::peer_drop_stashed_seed();   // peer: un-applied JOIN_WORLD_SEED chunks
    xrr_world_seed_clear();                     // host: "peers already hold this id" set
    xrr_physics_sync_reset();
    xrr_corpse_sync_reset();
    xrr_heli_sync_reset();
    XrrPdaSync::on_session_end();
    XrrSquadSync::clear();
    xrr_nameplates_reset();
    xrr_tags_clear();
    xrr_chat_clear();          // global chat history — only end_session clears it
    xrr_peer_pstor_reset();        // disarm reporter + drop diff baseline
    xrr_world_mdata_reset();       // host: disarm rotation + drop broadcast baseline
    disarm_peerdb_keep_live_on_next_load();   // an aborted transition can't outlive the session
    xrr_wounded_session_reset();   // exit a local wounded state at current HP + drop peer flags
    xrr_wounded_render_destroy();

    // Player manager — clears peers, ready-peers, and ID translation table.
    m_players.reset();

    // PeerDb is deliberately NOT cleared here: its lifetime is the WORLD, not
    // the session (cleared/reloaded by the xrr_on_alife_load seam). Clearing it
    // on session end made post-co-op solo autosaves write no sidecar — losing
    // peer data the world still contained.

    // Player dummy tracking — wipe host↔client ID maps.
    clear_player_dummy_maps();
    m_npc_inv_queue.clear();

    {
        std::lock_guard<std::mutex> lk(m_pending_disc_mutex);
        m_pending_disconnects.clear();
        m_pending_accepts.clear();
    }
    m_pending_client_connected.store(false);
    m_pending_session_lost.store(false);
    m_pending_session_reset.store(false);
    m_pending_close_reason[0] = 0;

    // Reset accumulator for bulk writer so a stray Flush doesn't re-emit stale entries.
    m_online_bulk.reset();

    // Discard any stale messages still in the inbound queue.
    m_rpc.flush();

    // ── Per-module session state ────────────────────────────────────────────
    // Where a new module's file-scope state is reset unless it needs a specific
    // seam — the ordered ones stay above (drop_host_actor_wire_id before the
    // flags flip, shroud_release before its flag, the clear_* before the maps).
    xrr::nethealth::clear();          // stale link warning must not reach the menu
    xrr_peer_report_session_reset();  // rank/rep, stats, condition, peer-var mirror
    xrr_item_condition_cap_clear();   // condition-mutate cap — item ids are session-scoped
    xrr_teleport_sync_reset();        // dedup window — session-scoped like the rest
    xrr_player_sync_reset();          // next session opens with a full send, not a delta
}

void XrrNetManager::connect(pcstr input)
{
    // Manual join is direct-IP only. SteamID-based P2P is reachable solely via
    // the Steam overlay/friends "Join Game" flow (on_join_requested → join_host) —
    // the old "type a SteamID here" branch was removed: a Steam user joins through
    // the overlay, a non-Steam user joins by IP, so manual id-entry was dead middle.
    if (strchr(input, '.'))
    {
        // CUIMessageBox::GetHost() reformats "IP:PORT" as "IP/port=PORT".
        // Normalize back to "IP:PORT" before parsing.
        char buf[64];
        xr_strcpy(buf, sizeof(buf), input);
        if (char* slash = strstr(buf, "/port="))
        {
            *slash = ':';
            memmove(slash + 1, slash + 6, strlen(slash + 6) + 1);
        }
        if (!strchr(buf, ':'))
            xr_strcat(buf, sizeof(buf), ":27015");
        join_host_lan(buf);
    }

    // A handle now exists → a connect is genuinely in flight (not an invalid
    // address). main_menu:Update polls this to raise the "Connecting..." dialog,
    // unifying the manual-IP and Steam-overlay join paths.
    if (m_client.is_connected())
        m_pending_show_connecting = true;
}

// ── GNS connection state callback ─────────────────────────────────────────────

void XrrNetManager::s_on_connection_changed(SteamNetConnectionStatusChangedCallback_t* info)
{
    if (s_instance) s_instance->on_connection_changed(info);
}

// Fires on the Steam callback thread (mt_SteamCallbackThread). Must not touch
// game state directly — stash the steam64 and let update() consume it on the
// main thread.
void XrrNetManager::on_join_requested(GameRichPresenceJoinRequested_t* p)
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
    m_pending_join_steam64.store(id, std::memory_order_relaxed);
}

void XrrNetManager::on_connection_changed(SteamNetConnectionStatusChangedCallback_t* info)
{
    // Runs on the GNS poll thread — must not touch main-thread state
    // (m_players, m_poll_group, m_is_host, xr_strings). Incoming conns are
    // classified by their listen socket instead of m_is_host, and all work is
    // handed to update() via the mutex-guarded pending queues.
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
            std::lock_guard<std::mutex> lk(m_pending_disc_mutex);
            m_pending_accepts.push_back(static_cast<u32>(conn));
        }
        else if (newState == k_ESteamNetworkingConnectionState_ClosedByPeer ||
                 newState == k_ESteamNetworkingConnectionState_ProblemDetectedLocally)
        {
            // Stash the raw conn only — conn→netid needs m_players, which the
            // main thread mutates. Resolved in drain_pending_disconnects.
            {
                std::lock_guard<std::mutex> lk(m_pending_disc_mutex);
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

#include "stdafx.h"
#include "pch_script.h"
#include "xrr_net_manager.h"
#include "xrr_net_handshake.h"
#include "xrr_net_rpc.h"
#include "xrr_perf_probe.h"   // xrr_probe_frame() — per-tick stutter/timer probe (docs/plans/perf/70)
#include "xrr_net_health.h"
#include "xrr_transport.h"  // single-point transport (Steam SDK or standalone GNS)
#include "../core/xrr_engine_bridge.h"
#include "../core/xrr_lua_call.h"
#include "../core/xrr_perf_stats.h"   // always-on workload counters (docs/plans/perf/10)
#include "../player/xrr_player_sync.h"
#include "../player/xrr_player_lean.h"
#include "../mirror/xrr_mirror_helpers.h"  // xrr_dummy_is_scoped — scope crow tier
#include "../sync/xrr_pda_sync.h"
#include "../sync/xrr_squad_sync.h"
#include "../sync/xrr_container_sync.h"
#include "../sync/xrr_entity_release.h"
#include "../sync/xrr_world_items.h"
#include "../sync/xrr_world_objects.h"
#include "../sync/xrr_destroyable_sync.h"
#include "../sync/xrr_heli_sync.h"
#include "../sync/xrr_npc_lock.h"
#include "../sync/xrr_trade_sync.h"
#include "../sync/xrr_artifact_sync.h"
#include "../sync/xrr_telekinesis_sync.h"
#include "../sync/xrr_physics_sync.h"
#include "../sync/xrr_relation_sync.h"
#include "../sync/xrr_tag_sync.h"
#include "../sync/xrr_chat.h"
#include "../mirror/xrr_mirror_apply.h"
#include "xrr_rpc_monster_ability.h"
#include "Level.h"
#include "Actor.h"
#include "InventoryOwner.h"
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

// Defined in xrr_alife_send.cpp. Runs Lua xrr_corpse_finalize (create_release_item
// + actor_on_loot_money) then schedules the deferred corpse broadcast. Called by
// XrrNetManager::tick_pending_death_drops when a 1.5 s fallback fires.
void xrr_finalize_corpse(u16 npc_id);

// Death-drop fallback window. CStalkerActionDead caps the death-grip burst at
// 500 ms; SetDropManual → DropItem → OnItemDrop typically completes within
// ~1 tick after that. 1500 ms covers both phases plus generous slack for
// planner-stuck / instant-destroyed NPCs that won't fire OnItemDrop at all.
static constexpr u32 DEATH_DROP_DEADLINE_MS = 1500;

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
    // MCM "player_name" is the single source of truth (Lua calls SetNickName at
    // module load). Seed "Player" — never the Steam persona — so a HELLO that
    // races ahead of the Lua override still sends a deterministic name.
    m_nickname = "Player";
    xr_strcpy(m_nickname_hello, sizeof(m_nickname_hello), m_nickname.c_str());
    Msg("[xrRazom] self_id=%llu nickname=%s mode=%d",
        m_lan_id, m_nickname.c_str(), (int)xrr::transport::mode());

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
            // Never read the m_nickname xr_string here — SetNickName reassigns it
            // on the main thread (MCM RestoreSettings). Use the fixed snapshot.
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
    Msg("[xrRazom] set_game_loaded(%s)  was=%s  queue=%u  is_host=%d",
        loaded ? "true" : "false", was ? "true" : "false",
        (u32)m_rpc.queue_size(), (int)m_is_host);
    if (loaded)
    {
        CActor* actor = Actor();
        u32 money = actor ? actor->get_money() : 0;
        Msg("[xrRazom] set_game_loaded(true): actor money=%u, pending_restore=%s",
            money, m_pending_restore.has_pending() ? "yes" : "no");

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

void XrrNetManager::set_max_players(int n)            { m_max_players = n; }
void XrrNetManager::set_host_auto_config(bool enabled, bool want_steam, u16 port)
{
    m_host_auto_enabled = enabled;
    m_host_auto_steam   = want_steam;
    m_host_auto_port    = port;
}
void XrrNetManager::set_friendly_fire(bool enabled)
{
    if (m_friendly_fire == enabled) return;
    m_friendly_fire = enabled;
    Msg("[xrRazom] friendly_fire = %s", enabled ? "on" : "off");

    // FF gates only whether player→player hits are relayed as authoritative damage
    // to the target peer (see CProxyStalker::Hit / xrr_relay_npc_hit_to_peer). Proxies
    // stay permanently invulnerable to local damage either way, so there is nothing
    // to re-apply on the spawned avatars here.
}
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

// ── Pending death-drop tracking ──────────────────────────────────────────────

void XrrNetManager::mark_pending_death_drop(u16 npc_id)
{
    m_pending_death_drop[npc_id] = Device.dwTimeGlobal + DEATH_DROP_DEADLINE_MS;
}

bool XrrNetManager::is_pending_death_drop(u16 npc_id) const
{
    return m_pending_death_drop.count(npc_id) > 0;
}

void XrrNetManager::clear_pending_death_drop(u16 npc_id)
{
    m_pending_death_drop.erase(npc_id);
}

void XrrNetManager::tick_pending_death_drops()
{
    if (m_pending_death_drop.empty()) return;
    const u32 now = Device.dwTimeGlobal;

    // Collect expirations first, then finalize — xrr_finalize_corpse can
    // mutate inventories (alife_release on excess ammo etc.) which could fire
    // re-entrant OnItemDrop into clear_pending_death_drop, which would
    // invalidate the iterator if we erased mid-loop.
    xr_vector<u16> expired;
    for (auto it = m_pending_death_drop.begin(); it != m_pending_death_drop.end(); )
    {
        if (now >= it->second)
        {
            expired.push_back(it->first);
            it = m_pending_death_drop.erase(it);
        }
        else
            ++it;
    }

    for (u16 npc_id : expired)
    {
        Msg("[xrRazom] death-drop deadline fallback: finalizing corpse id=%u", npc_id);
        xrr_finalize_corpse(npc_id);
    }
}

// ── ID translation ────────────────────────────────────────────────────────────

u16 XrrNetManager::get_local_id_by_server_id(u16 server_id) const
{
    return m_players.local_id(server_id);
}

u16 XrrNetManager::get_server_id_by_local_id(u16 local_id) const
{
    return m_players.server_id(local_id);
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
                m_rpc.enqueue(msgs[i]->m_conn,
                              msgs[i]->m_pData,
                              static_cast<u32>(msgs[i]->m_cbSize));
                msgs[i]->Release();
            }
            if (n < 64) break;
        }
    }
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
        // (xrr_peer_wants_crow) so distant scoped targets are simulated per-frame.
        v.scoped = xrr_dummy_is_scoped(dummy);
        v.hid    = hid;   // stable per-peer key for the occlusion cache (plan 2 C)

        m_sched_peer_views.push_back(v);
    }
}

void XrrNetManager::update(lua_State* L)
{
    // Perf probe (docs/plans/perf/70): first thing every tick. Off (default) it
    // is a single cvar compare + return, so the SP path is byte-identical. This
    // is update()'s single call site (CActor::UpdateCL -> xrr_tick -> update),
    // and dwFrame keys the frame boundary — robust to update() being skipped on
    // paused frames.
    xrr_probe_frame();

    if (!m_L && L) m_L = L;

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
        // still null (the menu drives us via tick(), not update(L)), so the
        // OnSessionLost Lua callback below never fires — the connect watchdog in
        // ui_main_menu:Update reads m_pending_error instead. Mid-game loss keeps
        // the generic message; the host's debug string is for the connect case.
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

    // Peer-side dispatch gate (m_game_loaded) is Lua-driven: flipped from
    // xrr_callbacks.actor_on_first_update once the actor binder's first update runs.
    // It deliberately follows the binder coming alive rather than racing ahead of it
    // from C++ — opening it early (on bReady) ran Phase B during the actor load window
    // and left the peer binder un-scheduled (actor_on_update never fired → consume
    // lock). See the [peer consume lock / binder stall] note.

    // Host auto-start: fire once the level is ready, off the engine tick rather
    // than Lua's actor_on_first_update — that callback can be skipped by a load race,
    // which would otherwise leave hosting silently off. m_host_auto_* config is
    // mirrored from MCM unconditionally (see set_host_auto_config), so this gate
    // depends only on engine state, not on any Lua callback firing. (Unlike the peer
    // dispatch gate, host auto-start spawns nothing into the actor's load window, so
    // it is safe to drive from the engine tick.)
    //
    // The m_host_auto_attempted latch is a once-per-world-entry DECISION window, not
    // a once-per-successful-host latch. It is consumed the first ready frame whether
    // or not we host (e.g. a connected peer skips hosting but still consumes it), and
    // re-armed only on a fresh local-actor net_Spawn (on_local_actor_net_spawned) —
    // NOT in end_session. This mirrors the original Lua actor_on_first_update, which
    // evaluated `not XrrIsHosted() and not XrrIsConnected()` exactly once and never
    // again. Without this, a mid-game disconnect (end_session, same actor, no
    // net_Spawn) re-armed the latch and a peer who had just left a session would
    // auto-host on port 27015 — then its own reconnect timed out against that socket.
    if (!m_host_auto_attempted
        && g_pGameLevel && g_pGameLevel->bReady && Actor()
        && 0 != xr_strcmp("fake_start", Level().name().c_str()))
    {
        m_host_auto_attempted = true;   // decision window for this world-entry consumed
        if (m_host_auto_enabled && !m_is_host && !m_client.is_connected())
        {
            int mode = start_host_auto(m_host_auto_port, m_host_auto_steam);
            if (L)
            {
                lua_pushinteger(L, mode);
                lua_pushinteger(L, m_host_auto_port);
                xrr_lua_call_safe(L, "OnHostAutoStarted", 2);
            }
        }
    }

    if (m_game_loaded)
    {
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

        m_pending_restore.tick(m_player_sync);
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
        // Peerless-host gate (plan 5): a solo player with MCM auto-host on is
        // "in session" from world entry — don't run the equipment poll for
        // receivers that don't exist. Join re-seeds via send_full/send_equipped.
        if (!m_is_host || !m_players.peers().empty())
            xrr_player_sync_poll_equipped(this);
        xrr_player_quickslots_poll(this);
        poll_peer_progress();
        xrr_tick_gravi_waves();
        xrr_tick_container_refresh();
        xrr_tick_deferred_box_send();
        xrr_tick_pending_box_loot();
        xrr_tick_box_content_push();
        xrr_tick_deferred_corpse_broadcast();
        tick_pending_death_drops();
        xrr_tick_pending_news();
        xrr_tick_pending_item_props();
        xrr_world_items_update();
        xrr_npc_lock_tick();
        xrr_tick_trade_open();
        xrr_tick_pending_trader_stock();
        xrr_tick_restock_diffs();
        xrr_probe_zone_end(XPZ_POLLS);
    }

    // Refresh the per-frame peer-proxy view cache (position + facing) that feeds the
    // scheduler's peer-aware hooks: the AI-think bubble (CCustomMonster::shedule_Scale
    // via xrr_nearest_peer_dist_sq) and the per-frame UpdateCL crow wedge
    // (AlwaysTheCrow via xrr_peer_wants_crow_id). Deliberately independent of the
    // broadcast settle gate below — NPC scheduling must track peers even mid
    // level-transition. The crow SET is derived from the views (plan 2 Stage A):
    // one geometry pass per frame over the broadcast's NPC registry, instead of
    // per-call wedge math in every AlwaysTheCrow.
    if (m_is_host && m_game_loaded && !m_players.peers().empty())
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
    if (m_is_host && m_game_loaded && !m_players.peers().empty()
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

    // NPC shot replication: drained every tick, deliberately outside the broadcast
    // settle gate above. It's a reliable, un-gated discrete-event channel (not the
    // throttled state stream), so it must not stall through a level-transition
    // settle and dump a backlog when the gate reopens. Mirrors not yet spawned on a
    // peer resolve to no client on receipt and are skipped — safe to flush anytime.
    if (m_is_host && m_game_loaded && !m_players.peers().empty())
    {
        xrr_probe_zone_begin(XPZ_PLAYER_SYNC);
        m_ai_broadcast.flush_npc_shots(this);
        xrr_probe_zone_end(XPZ_PLAYER_SYNC);
    }

    if (!m_is_host && m_game_loaded && m_client.is_connected())
    {
        xrr_probe_zone_begin(XPZ_PLAYER_SYNC);
        m_phys_broadcast.on_peer_tick(Device.dwTimeDelta, this);
        xrr_probe_zone_end(XPZ_PLAYER_SYNC);
    }

    // PLAYER_STATE: suppressed on the peer while the level-transition load-screen
    // hold is armed. The sim runs behind the held load screen (so the bulk applies)
    // but the actor isn't truly live yet — streaming its position would put the
    // peer in the host's view before the host has finished placing the world.
    // m_pending_world_sync is always false on host/solo, so this only affects a
    // held peer.
    // Peerless-host gate (plan 5): skip actor-state sampling/serialization when
    // hosting with zero peers (send_rpc_all would be a no-op loop anyway). The
    // alive→dead PLAYER_DIED edge is safe to skip too — no receiver existed to
    // miss it; a later joiner learns alive/dead state from the join snapshot
    // (xrr_player_sync_send_full + restore path).
    if (m_game_loaded && !m_pending_world_sync
        && (m_is_host ? !m_players.peers().empty() : m_client.is_connected()))
    {
        xrr_probe_zone_begin(XPZ_PLAYER_SYNC);
        xrr_player_sync_tick(this);
        xrr_probe_zone_end(XPZ_PLAYER_SYNC);
    }

    // Actor (player) per-shell fire flush — every tick (full rate), NOT the ~17Hz
    // PLAYER_STATE cadence: discrete shells must reach proxies promptly. Reliable +
    // coalesced; clears the accumulator each tick so it never backlogs. Counterpart
    // to flush_npc_shots above.
    // NOT peer-gated on the host (unlike the two senders above): the flush also
    // CLEARS the shell accumulator — skipping it while peerless would bank
    // shells and burst-replay them on the first peer's join. The peerless cost
    // is a no-op fanout; leave it.
    if (m_game_loaded && (m_is_host || m_client.is_connected()))
    {
        xrr_probe_zone_begin(XPZ_PLAYER_SYNC);
        flush_actor_shots();
        xrr_probe_zone_end(XPZ_PLAYER_SYNC);
    }

    if (m_game_loaded && !m_is_host && m_client.is_connected())
    {
        xrr_probe_zone_begin(XPZ_PLAYER_SYNC);
        xrr_player_inventory_tick(this);
        xrr_tick_pending_parts_resync();
        xrr_probe_zone_end(XPZ_PLAYER_SYNC);
    }

    XrrPdaSync::update();
    XrrSquadSync::update();

    update_connection_health();

    if (is_session_active())
        xrr_stats_maybe_log(Device.dwTimeGlobal);

    bool has_peers = !m_players.peers().empty();
    if (m_is_host && !m_had_peers && has_peers)
        xrr_net_unpause_for_multiplayer();
    m_had_peers = has_peers;
}

// Peer-side: report rank/reputation to the host when it changes. Rank/rep are
// peer-authored (a dozen local game_statistics sources the host never sees), so
// the host persists them via PEER_PROGRESS rather than recomputing on the proxy.
// Throttled and change-gated — rank/rep move rarely, so this is near-silent.
void XrrNetManager::poll_peer_progress()
{
    if (m_is_host || !m_client.is_connected()) return;

    CActor* actor = Actor();

    // Actor-identity guard: on any reload/rejoin (level transition, same-level
    // QuickLoad, reconnect) the engine recreates the actor at its fresh-default
    // rank/rep. Detect the new CObject and disarm reporting until the host's RESTORE
    // re-seeds the baseline — otherwise a poll in that window ships the default and
    // clobbers the persisted PeerDb value. seed_peer_progress_baseline records the
    // restored actor pointer too, so the two orderings (poll-first / restore-first)
    // both converge without a spurious disarm.
    if (static_cast<const void*>(actor) != m_last_actor_ptr)
    {
        m_last_actor_ptr = static_cast<const void*>(actor);
        m_peer_progress_inited = false;
        return;
    }
    if (!m_peer_progress_inited) return;
    if (++m_peer_progress_ctr < 30) return;   // ~0.5 s at 60 fps
    m_peer_progress_ctr = 0;

    CInventoryOwner* iown = smart_cast<CInventoryOwner*>(actor);
    if (!iown) return;

    const s32 rank = iown->Rank();
    const s32 rep  = iown->Reputation();

    // Mirror the client rank/rep onto the alife server entity every tick the PDA
    // could be read — the leaderboard reads the SE, which the peer never refreshes
    // via save. Cheap; runs regardless of whether the value changed (the local kill
    // cascade climbs the client between reports).
    xrr_sync_actor_se_progress(rank, rep);

    if (rank == m_last_sent_rank && rep == m_last_sent_rep) return;

    m_last_sent_rank = rank;
    m_last_sent_rep  = rep;
    rpc_peer_progress_report(rank, rep);
}

// ~1 Hz: gather the connections this process owns and drive the local
// connection-health indicator (reuses vanilla max_ping_warn_*). Peer watches its
// single host link; host watches every peer link and shows the worst. Local-only
// — no wire traffic. When no session is active, clear so nothing lingers.
void XrrNetManager::update_connection_health()
{
    const u32 now = Device.dwTimeGlobal;
    if (now < m_net_health_next_ms) return;
    m_net_health_next_ms = now + 1000;

    xr_vector<xrr::nethealth::WatchedConn> conns;
    // Only watch links during a loaded session: the inbound-silence trigger
    // assumes the remote streams continuously (player state / AI bulk), which
    // is only true in-game. Join/load phases have legitimate quiet gaps and
    // the on-screen warning can't usefully render there anyway.
    if (!m_game_loaded)
    {
        xrr::nethealth::evaluate(conns);  // empty → clears state + indicator
        return;
    }
    if (m_is_host)
    {
        // Labelled per peer so the on-screen line names the affected player.
        for (const auto& p : m_players.peers())
            if (p.conn != k_HSteamNetConnection_Invalid)
                conns.push_back({ p.conn, p.nickname.c_str() });
    }
    else if (m_client.is_connected())
    {
        // Unlabelled: the peer's one link is always "my connection to the host".
        conns.push_back({ m_client.connection(), nullptr });
    }

    xrr::nethealth::evaluate(conns);  // empty → clears the indicator
}

void XrrNetManager::seed_peer_progress_baseline(s32 rank, s32 rep)
{
    m_last_sent_rank = rank;
    m_last_sent_rep  = rep;
    m_last_actor_ptr = static_cast<const void*>(Actor());
    m_peer_progress_inited = true;
}

// Peer-side: Lua pushes the freshly serialized game_statistics blob here (~1 s, and a
// final flush on level-change). We own the arming + change-gate so the report mirrors
// poll_peer_progress's race discipline: on actor recreation (level transition / rejoin)
// the local game_statistics resets to zero before the host's RESTORE lands — detect the
// new CObject and disarm until seed_peer_stats_baseline re-arms, else we'd ship zeros
// and clobber the persisted PeerDb blob.
void XrrNetManager::set_local_stats_blob(pcstr blob)
{
    if (m_is_host || !m_client.is_connected()) return;
    m_local_stats_blob = blob ? blob : "";

    const void* actor = static_cast<const void*>(Actor());
    if (actor != m_last_actor_ptr_stats)
    {
        m_last_actor_ptr_stats = actor;
        m_peer_stats_inited = false;
        return;
    }
    if (!m_peer_stats_inited) return;
    if (m_local_stats_blob.empty() || m_local_stats_blob == m_last_sent_stats_blob) return;

    m_last_sent_stats_blob = m_local_stats_blob;
    rpc_peer_stats_report(m_local_stats_blob.c_str());
}

void XrrNetManager::seed_peer_stats_baseline(pcstr blob)
{
    m_last_sent_stats_blob = blob ? blob : "";
    m_last_actor_ptr_stats = static_cast<const void*>(Actor());
    m_peer_stats_inited    = true;
}

// PEER_CONDITION reporter — identical arming/gating discipline as the stats blob:
// the fresh new-game actor (level transition / rejoin) resets satiety/thirst/sleep
// to defaults before the host's RESTORE lands, so detect the new CObject and stay
// disarmed until seed_peer_condition_baseline re-arms — else we'd ship the default
// (full satiety, zero thirst/sleep) and clobber the persisted PeerDb blob.
void XrrNetManager::set_local_condition_blob(pcstr blob)
{
    if (m_is_host || !m_client.is_connected()) return;
    m_local_condition_blob = blob ? blob : "";

    const void* actor = static_cast<const void*>(Actor());
    if (actor != m_last_actor_ptr_condition)
    {
        m_last_actor_ptr_condition = actor;
        m_peer_condition_inited = false;
        return;
    }
    if (!m_peer_condition_inited) return;
    if (m_local_condition_blob.empty() || m_local_condition_blob == m_last_sent_condition_blob) return;

    m_last_sent_condition_blob = m_local_condition_blob;
    rpc_peer_condition_report(m_local_condition_blob.c_str());
}

void XrrNetManager::seed_peer_condition_baseline(pcstr blob)
{
    m_last_sent_condition_blob = blob ? blob : "";
    m_last_actor_ptr_condition = static_cast<const void*>(Actor());
    m_peer_condition_inited    = true;
}

void XrrNetManager::tick()
{
    lua_State* L = ai().script_engine().lua();
    if (L) update(L);
}

// ── block_info_portion (host-only guard, no wire message) ─────────────────────

void XrrNetManager::block_info_portion(pcstr name)
{
    m_blocked_info_portions.emplace_back(name);
}

bool XrrNetManager::is_blocked_info_portion(pcstr name) const
{
    for (const auto& b : m_blocked_info_portions)
        if (b == name) return true;
    return false;
}


// ── Player dummy NPC management ───────────────────────────────────────────────

void XrrNetManager::register_player_dummy(u64 peer_netid, u32 host_id, u16 client_id)
{
    m_dummies.add(peer_netid, host_id, client_id);

    // Player dummies (proxies) are mirror-registry members for AI suppression /
    // NET interp, but carry no sync-uid: their lifecycle is proxy spawn/teardown
    // (release_player_dummy → remove by host id), never ENTITY_RELEASED. uid=0.
    m_mirrors.add(0, host_id, client_id);
    m_players.register_id(static_cast<u16>(host_id), client_id);

    if (g_pGameLevel)
        xrr_install_player_lean(Level().Objects.net_Find(client_id));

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

    if (r.host_id != 0)
    {
        m_mirrors.remove(r.host_id);
        m_players.unregister_server_id(static_cast<u16>(r.host_id));
    }
    if (r.client_id != u16(-1))
    {
        if (g_pGameLevel)
            Level().MapManager().RemoveMapLocation("green_location", r.client_id);
        m_mirrors.release_detector(r.client_id);
    }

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
    // mirror entity with a separate local ID — see xrr_mirror_spawn.cpp:86-91).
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

    SteamNetworkingSockets()->SendMessageToConnection(
        m_client.connection(),
        pkt.data(), pkt.size(),
        k_nSteamNetworkingSend_Reliable,
        nullptr);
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
        SteamNetworkingSockets()->SendMessageToConnection(
            peer.conn,
            full_raw_packet.data(), full_raw_packet.size(),
            k_nSteamNetworkingSend_Reliable,
            nullptr);
    }
}

void XrrNetManager::send_rpc_all_except(HSteamNetConnection exclude, XrrMsgType type, const xr_vector<u8>& payload)
{
    if (m_players.peers().empty()) return;
    xr_vector<HSteamNetConnection> conns;
    conns.reserve(m_players.peers().size());
    for (const auto& p : m_players.peers())
        if (p.conn != exclude) conns.push_back(p.conn);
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
        // Steam P2P uses virtual_port (a Steam-internal logical channel, NOT a UDP
        // port). join_host()'s overlay-join drain connects on virtual_port=0 by
        // default — the two MUST match. Passing the LAN UDP port here made the
        // host listen on virtual_port 27015 while peers targeted 0, so rendezvous
        // silently failed with generic timeout (end_reason 5003) and no transport
        // was ever selected.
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

void XrrNetManager::destroy_session_mirrors()
{
    if (!m_mirrors.client_ids().empty())
    {
        const CALifeSimulator* ca = ai().get_alife();
        u32 destroyed = 0;
        for (u16 cid : m_mirrors.client_ids())
        {
            if (!ca || !ca->objects().object(cid, true)) continue;
            // online  → single GE_DESTROY: Process_event_destroy recursively
            //           rejects (detaches) + destroys every inventory child
            //           before the parent.
            // offline → alife->release, which also recursively releases children.
            // (Replaces the hand-rolled online/offline branch + per-child loop.)
            xrr_release_entity(cid);
            ++destroyed;
        }
        if (destroyed)
            Msg("[xrRazom] end_session: destroyed %u mirror/proxy entities", destroyed);
    }
    m_mirrors.clear();
}

void XrrNetManager::end_session()
{
    Msg("[xrRazom] end_session: is_host=%d is_lan=%d client_connected=%d",
        m_is_host, m_is_lan, m_client.is_connected());

    // Drop the connection-health indicator so a stale warning never bleeds into
    // the main menu / next session.
    xrr::nethealth::clear();
    m_net_health_next_ms = 0;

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
        m_client.disconnect();
    }

    // Destroy poll group — created on start_host/start_host_lan, never torn down elsewhere.
    if (m_poll_group != k_HSteamNetPollGroup_Invalid)
    {
        SteamNetworkingSockets()->DestroyPollGroup(m_poll_group);
        m_poll_group = k_HSteamNetPollGroup_Invalid;
    }

    destroy_session_mirrors();
    xrr_clear_monster_ability_state();
    clear_pending_join();
    clear_pending_faction();   // else a later SOLO new game inherits the co-op faction
    m_is_host       = false;
    m_is_lan        = false;
    m_game_loaded   = false;
    m_join_complete = false;
    m_had_peers     = false;
    m_pending_auto_rejoin     = false;  // else host-quit during a queued rejoin boots an unwanted new game
    m_pending_show_connecting = false;
    m_host_directed_level_change = false;  // host-directed transition can't outlive the session
    m_peer_progress_inited = false;  // re-arm: next session waits for its own RESTORE
    m_last_actor_ptr       = nullptr;
    // Re-arm the stats + condition reporters the same way — the allocator can
    // reuse the actor address on rejoin, defeating the actor-ptr guard, and a
    // zeroed blob shipped before the host's RESTORE clobbers PeerDb.
    m_peer_stats_inited        = false;
    m_last_actor_ptr_stats     = nullptr;
    m_local_stats_blob.clear();
    m_last_sent_stats_blob.clear();
    m_peer_condition_inited    = false;
    m_last_actor_ptr_condition = nullptr;
    m_local_condition_blob.clear();
    m_last_sent_condition_blob.clear();
    m_pending_actor_shots = 0;   // drop any un-flushed local-actor shells (ACTOR_SHOTS)
    // Level-transition load-screen hold + host broadcast-settle state.
    m_pending_world_sync   = false;
    m_join_bulk_received   = false;
    m_host_post_transition = false;
    m_broadcast_resume_at  = 0;
    m_deferred_client_ready.clear();
    clear_pending_restore();
    xrr_clear_synced_containers();
    xrr_clear_pending_npc_lock();
    xrr_world_items_clear();   // releases shared mirror map via xrr_mirror_map_release_all
    xrr_world_objects_clear(); // drops world-object accumulator + fixup queue
    xrr_artifact_sync_clear();
    xrr_npc_lock_clear();
    xrr_trade_sync_clear();
    xrr_destroyed_clear();
    xrr_physics_sync_reset();
    xrr_corpse_sync_reset();
    xrr_heli_sync_reset();
    XrrPdaSync::on_session_end();
    XrrSquadSync::clear();
    xrr_nameplates_reset();
    xrr_tags_clear();
    xrr_chat_clear();          // global chat history — only end_session clears it

    // Player manager — clears peers, ready-peers, and ID translation table.
    m_players.reset();

    // PeerDb is deliberately NOT cleared here: its lifetime is the WORLD, not
    // the session (cleared/reloaded by the xrr_on_alife_load seam). Clearing it
    // on session end made post-co-op solo autosaves write no sidecar — losing
    // peer data the world still contained.

    // Player dummy tracking — wipe host↔client ID maps.
    clear_player_dummy_maps();
    m_npc_inv_queue.clear();
    m_blocked_info_portions.clear();
    m_item_condition_sent.clear();  // condition-mutate rate cap — item ids are session-scoped

    {
        std::lock_guard<std::mutex> lk(m_pending_disc_mutex);
        m_pending_disconnects.clear();
        m_pending_accepts.clear();
    }
    m_pending_client_connected.store(false);
    m_pending_session_lost.store(false);
    m_pending_session_reset.store(false);
    m_pending_close_reason[0] = 0;
    m_pending_death_drop.clear();

    // Reset accumulator for bulk writer so a stray Flush doesn't re-emit stale entries.
    m_online_bulk.reset();

    // Discard any stale messages still in the inbound queue.
    m_rpc.flush();

    // Reset player-sync baseline so the next session starts with a fresh full send.
    xrr_player_sync_reset();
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
            m_client.assign_connection(k_HSteamNetConnection_Invalid);
            m_pending_session_lost.store(true);
        }
    }
}

#include "stdafx.h"
#include "pch_script.h"
#include "xrr_net_manager.h"
#include "xrr_link.h"
#include "xrr_host_transition.h"
#include "xrr_world_entry.h"
#include "xrr_net_handshake.h"
#include "xrr_net_rpc.h"
#include "xrr_send.h"
#include "xrr_perf_probe.h"
#include "xrr_net_health.h"
#include "xrr_transport.h"
#include "xrr_item_intent_send.h"
#include "xrr_rpc_world.h"
#include "xrr_rpc_join.h"
#include "xrr_sched_views.h"
#include "xrr_time_authority.h"
#include "../core/xrr_engine_bridge.h"
#include "../core/xrr_lua_call.h"
#include "../core/xrr_perf_stats.h"
#include "../core/xrr_id_space.h"
#include "../core/xrr_lifetime.h"
#include "../player/xrr_player_sync.h"
#include "../player/xrr_emote.h"
#include "../player/xrr_peer_proxy.h"
#include "../mirror/xrr_mirror_helpers.h"
#include "../sync/xrr_mcm_sync.h"
#include "../sync/xrr_pda_sync.h"
#include "../sync/xrr_squad_sync.h"
#include "../sync/xrr_container_sync.h"
#include "../sync/xrr_container_intent.h"
#include "../sync/xrr_possession.h"
#include "../sync/xrr_entity_release.h"
#include "../sync/xrr_item_facts.h"
#include "../sync/xrr_item_facts_host.h"
#include "../sync/xrr_item_facts_peer.h"
#include "../sync/xrr_creation_rows.h"
#include "../sync/xrr_squad_rows.h"
#include "../sync/xrr_item_se_data.h"
#include "../sync/xrr_world_objects.h"
#include "../sync/xrr_world_seed.h"
#include "../sync/xrr_world_rows.h"
#include "../sync/xrr_destroyable_sync.h"
#include "../sync/xrr_heli_sync.h"
#include "../sync/xrr_mounted_gun_sync.h"
#include "../sync/xrr_vehicle_sync.h"
#include "../sync/xrr_level_music_sync.h"
#include "../sync/xrr_npc_lock.h"
#include "../sync/xrr_npc_info_sync.h"
#include "../sync/xrr_trade_sync.h"
#include "../sync/xrr_artifact_sync.h"
#include "../sync/xrr_telekinesis_sync.h"
#include "../sync/xrr_physics_sync.h"
#include "../sync/xrr_relation_sync.h"
#include "../sync/xrr_disguise_sync.h"
#include "../sync/xrr_peer_report.h"
#include "../sync/xrr_teleport_sync.h"
#include "../sync/xrr_rename_sync.h"
#include "../sync/xrr_tag_sync.h"
#include "../sync/xrr_map_mark_sync.h"
#include "../sync/xrr_chat.h"
#include "../sync/xrr_wounded.h"
#include "../sync/xrr_voice.h"
#include "../sync/xrr_peer_pstor.h"
#include "../sync/xrr_peer_mdata.h"
#include "../sync/xrr_world_mdata.h"
#include "../mirror/xrr_mirror_apply.h"
#include "xrr_rpc_monster_ability.h"
#include "../../xrEngine/defines.h"
#include "../../xrSound/Sound.h"
#include "Level.h"
#include "Actor.h"
#include "Actor_Flags.h"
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
#include "string_table.h"
#include "xrEngine/x_ray.h"
#include "xrEngine/xr_ioconsole.h"
#include "../core/xrr_buf.h"
#include "../player/xrr_player_roster.h"
#include "ui/UIMessageBoxEx.h"
#include <steam/isteamfriends.h>
#include <algorithm>
#include <random>

XrrNetManager* XrrNetManager::s_instance = nullptr;

extern string_path g_last_saved_game;
void xrr_tick_pending_news(XrrHost& host);

// Host save-load menu block: a menu page created mid-load is freed by the VM reset
// while the menu stays registered and flagged active.
static bool s_host_menu_block       = false;
static u32  s_host_menu_block_until = 0;   // Device.dwTimeGlobal ms

// No deadline, unlike the menu block: armed and cleared inside one synchronous
// (pcall-guarded) Lua callback.
static bool s_peer_dialog_active = false;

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

XrrHost* xrr_host()
{
    XrrNetManager* mgr = XrrNetManager::get();
    return mgr && mgr->is_host() ? &mgr->m_host_ctx : nullptr;
}

XrrPeer* xrr_peer()
{
    XrrNetManager* mgr = XrrNetManager::get();
    return mgr && mgr->is_session_active() && !mgr->is_host() ? &mgr->m_peer_ctx : nullptr;
}

bool xrr_is_peer_session()
{
    return xrr_peer() != nullptr;
}

bool xrr_is_host_session()
{
    return xrr_host() != nullptr;
}

bool xrr_session_active()
{
    XrrNetManager* mgr = XrrNetManager::get();
    return mgr && mgr->is_session_active();
}

bool xrr_has_active_peers()
{
    XrrNetManager* mgr = XrrNetManager::get();
    return mgr && mgr->has_active_peers();
}

bool xrr_world_ready()
{
    return g_pGameLevel && g_pGameLevel->bReady && g_actor && !g_actor->getDestroy();
}

void xrr_tick()
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (lua_State* L = mgr ? mgr->lua_state() : nullptr)
        mgr->update(L, true);
}

void xrr_menu_tick()
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (lua_State* L = mgr ? mgr->lua_state() : nullptr)
        mgr->update(L, false);
}

void xrr_on_local_actor_net_spawned()
{
    if (XrrNetManager* mgr = XrrNetManager::get())
        mgr->on_local_actor_net_spawned();
}

void xrr_on_world_pass_begin()
{
    if (XrrNetManager* mgr = XrrNetManager::get())
        mgr->on_world_pass_begin();
}

void xrr_on_world_pass_end()
{
    if (XrrNetManager* mgr = XrrNetManager::get())
        mgr->on_world_pass_end();
}

void xrr_on_level_objects_removed()
{
    if (XrrNetManager* mgr = XrrNetManager::get())
        mgr->end_objects();
}

void xrr_on_level_net_stop()
{
    if (XrrNetManager* mgr = XrrNetManager::get())
        mgr->on_level_net_stop();
}

XrrNetManager::XrrNetManager()
{
    // Never the Steam persona. A Steam +connect cold start constructs this before
    // the user.ltx replay, whose change hooks then push the saved values.
    set_nickname(g_xrr_player_name);
    Msg("[xrRazom] self_id=%llu nickname=%s mode=%d",
        m_link.lan_id(), m_nickname.c_str(), (int)xrr::transport::mode());

    // A fresh install has no user.ltx line to replay: this is the only push of
    // the compiled defaults. set_draw_player_marks acts only on an edge.
    m_show_marks = xrr_setting(XRR_SET_SHOW_MARKS);
    xrr_settings_apply_all();
}

XrrNetManager::~XrrNetManager()
{
    xr_delete(m_join_question_box);
}

u64 XrrNetManager::get_my_snetid() const
{
    return m_link.self_id();
}

pcstr XrrNetManager::get_nickname() const
{
    return m_nickname.c_str();
}

void XrrNetManager::set_nickname(pcstr name)
{
    // Canonical at the source: the host rejects a HELLO name sanitizing would change.
    m_nickname = xrr_sanitize_player_name(name);
    if (m_nickname.empty()) m_nickname = "Player";
    // Options must show the name in use (a host rename sanitizes it); persisting is the caller's.
    xr_strcpy(g_xrr_player_name, sizeof(g_xrr_player_name), m_nickname.c_str());
    m_link.set_hello_nickname(m_nickname.c_str());
}

bool XrrNetManager::has_peer_data_lua(pcstr nickname) const
{
    const PeerPlayerData* pd = m_peer_db.find(nickname);
    return pd && pd->has_character;
}

void XrrNetManager::on_world_pass_begin()
{
    if (m_world_live != XrrWorldLive::Armed || !xrr_world_ready()) return;
    m_world_live = XrrWorldLive::Opened;

    // The script VM is rebuilt per game start; the first-update readers see the globals.
    sync_lua_session_flags(true);

    // Second seam for the LOAD_LEVEL lease: net_start2 misses it on a save-load rejoin.
    if (!m_is_host)
        xrr::idspace::peer_apply_stashed_lease();

    // From here a LOAD_LEVEL is a new move, not this boot's request. Ahead of the
    // replay: its JOIN_PRE_COMPLETE moves the phase on from Hold.
    if (xrr_world_entry().booting())
        xrr_world_entry().enter(xrr_world_entry().behind_load_screen() ? XrrEntryPhase::Hold
                                                                       : XrrEntryPhase::LiveUnjoined,
                                "first update");

    if (!m_is_host && is_session_active())
    {
        xr_vector<XrrRawMessage> held;
        xrr_world_entry().take_held_actor_state(held);
        if (lua_State* LL = ai().script_engine().lua())
            for (auto& msg : held)
                m_rpc.dispatch_one(LL, msg.sender, msg.data, msg.recv_ms);
        Msg("[xrRazom] actor-state hold: replayed %u before first update", (u32)held.size());
    }
}

void XrrNetManager::on_world_pass_end()
{
    if (m_world_live != XrrWorldLive::Opened) return;
    m_world_live = XrrWorldLive::Live;

    // The old setter's name stays in the text: tests and log_health match it.
    Msg("[xrRazom] set_game_loaded(true)  was=false  queue=%u  is_host=%d",
        (u32)m_rpc.queue_size(), (int)m_is_host);
    CActor* actor = Actor();
    Msg("[xrRazom] set_game_loaded(true): actor money=%u, pending_restore=%s",
        actor ? actor->get_money() : 0, m_pending_restore.has_pending() ? "yes" : "no");
    m_live_sent = false;

    // Queued PEER_LEVEL_REQUESTs survived the transition and name the level
    // just left; dispatching one would re-run the transition.
    if (xrr_host_transition().on_level_live())
        m_rpc.purge_type(XrrMsgType::PEER_LEVEL_REQUEST);
}

void XrrNetManager::leave_live_world(pcstr why)
{
    // Ended once per world: end_objects after an early leave finds it down.
    if (m_world_live == XrrWorldLive::Down) return;
    const bool was_live = is_game_loaded();
    // Only from an opened world: Opened is the lease's last seam. The stash belongs to the next world.
    if (!m_is_host && actor_state_open())
        xrr::idspace::peer_clear_lease_pool("world unload");
    m_world_live = XrrWorldLive::Down;
    Msg("[xrRazom] set_game_loaded(false)  was=%s  queue=%u  is_host=%d  (%s)",
        was_live ? "true" : "false", (u32)m_rpc.queue_size(), (int)m_is_host, why);
    m_ai_broadcast.reset();
    m_phys_broadcast.reset();
    m_corpse_broadcast.reset();
    xrr_player_sync_reset();
    sync_lua_session_flags(true);
}

void xrr_arm_host_menu_block()
{
    s_host_menu_block       = true;
    s_host_menu_block_until = Device.dwTimeGlobal + 30000;
}

void xrr_clear_host_menu_block()
{
    s_host_menu_block = false;
}

bool xrr_host_menu_blocked()
{
    if (!s_host_menu_block) return false;
    if (Device.dwTimeGlobal > s_host_menu_block_until)
    {
        s_host_menu_block = false;
        return false;
    }
    return true;
}

void xrr_set_peer_dialog_active(bool on) { s_peer_dialog_active = on; }
bool xrr_peer_dialog_active()            { return s_peer_dialog_active; }

static pcstr xrr_lookup_dummy_name(u16 id)
{
    if (const CALifeSimulator* ca = ai().get_alife())
        if (CSE_Abstract* se = ca->objects().object(id, true))
            if (auto* trader = smart_cast<CSE_ALifeTraderAbstract*>(se))
                return trader->m_character_name.c_str();
    return "";
}

void XrrNetManager::set_draw_player_marks(bool marks)
{
    if (m_show_marks == marks) return;
    m_show_marks = marks;
    Msg("[xrRazom] show_marks = %s", marks ? "on" : "off");

    if (!g_pGameLevel) return;
    auto& mm = Level().MapManager();
    for (u16 id : m_dummies.ids())
    {
        const bool has = mm.HasMapLocation("xrr_player_location", id);
        // CMapLocation caches its owner se_object at construction; a null one
        // crashes CMapLocation::UpdateSpot.
        const CALifeSimulator* ca = ai().get_alife();
        const bool owner_live = ca && ca->objects().object(id, true);
        if (marks && !has && owner_live)
        {
            if (CMapLocation* ml = mm.AddMapLocation("xrr_player_location", id))
                ml->SetHint(xrr_lookup_dummy_name(id));
        }
        else if (!marks && has)
        {
            mm.RemoveMapLocation("xrr_player_location", id);
        }
    }
    xrr_player_roster_tint_arrows(this);
}

void XrrNetManager::drain_pending_disconnects(lua_State* L)
{
    xr_vector<u32> discs;
    m_link.take_disconnects(discs);
    for (u32 conn_raw : discs)
    {
        const HSteamNetConnection conn = static_cast<HSteamNetConnection>(conn_raw);

        const u64 netid = m_players.netid_by_conn(conn);

        // A deferred CLIENT_READY replayed after its sender left would re-mark the
        // netid ready and skip the peer's real rejoin bulk.
        xrr_host_transition().drop_conn(conn);
        xrr_drop_held_hello(conn);

        if (netid == 0)
        {
            Msg("[xrRazom] Peer disconnected: conn=%u (unregistered)", conn_raw);
            continue;
        }
        unregister_peer(netid, L, "link closed");
    }
}

void XrrNetManager::unregister_peer(u64 netid, lua_State* L, pcstr why)
{
    const HSteamNetConnection conn = m_players.conn_by_netid(netid);
    if (conn == k_HSteamNetConnection_Invalid) return;
    Msg("[xrRazom] Peer disconnected: netid=%llu (%s)", netid, why);

    xr_string nick = m_players.peer_nickname(netid);
    const bool was_ready = m_players.was_ever_ready(netid);
    m_players.mark_departing(netid);

    // A peer dropping mid-dialog never sends NPC_UNLOCK: the NPCs it held are
    // force-unlocked below, or they stay un-talkable on the host and every mirror.
    xr_vector<u32> released_locks = xrr_npc_lock_release_all(conn);

    // Before the release: the avatar's exit broadcasts the vacancy, its destroy would not.
    xrr_vehicle_on_peer_departed(this, netid);
    xrr_proxy_release(netid);
    m_ai_broadcast.prune_peer(netid);
    XrrSquadSync::on_peer_disconnected(netid);
    xrr_map_focus_on_peer_left(netid);
    m_peer_db.mark_disconnected(nick.c_str(), xrr_game_time_now_ms());
    xrr_host_transition().clear_redirects(netid);
    xrr_host_transition().forget_save_load_notify(netid);
    xrr::idspace::host_free_lease(netid);
    // After the avatar destroy and the lease free, before remove_peer drops the nick.
    xrr_reserve_gear_ids_at_disconnect(netid);
    m_players.remove_peer(netid);

    // After remove_peer, so the unlock notice skips the leaver.
    for (u32 npc_host_id : released_locks)
        xrr_host_force_unlock_npc(npc_host_id);
    if (L)
    {
        xrr_lua_push_u64_str(L, netid);
        lua_pushstring(L, nick.c_str());
        lua_pushboolean(L, was_ready ? 1 : 0);
        xrr_lua_call_safe(L, "OnPlayerDisconnected", 3);
    }
}

// HELLO_MODS_DIFF precedes a rejection close; queued, it would die unlogged in
// end_session's flush. True when the packet is consumed.
static bool xrr_peer_msg_handled_inline(const u8* data, u32 size)
{
    if (size == 0 || static_cast<XrrMsgType>(data[0]) != XrrMsgType::HELLO_MODS_DIFF)
        return false;
    xr_vector<u8> raw;
    raw.assign(data, data + size);
    xrr_on_mods_diff_received(raw);
    return true;
}

// On the GetTickCount() clock. A load screen pulls nothing, so the pull time can
// trail the arrival by seconds.
static u32 transport_recv_ms(const SteamNetworkingMessage_t* msg)
{
    const SteamNetworkingMicroseconds held_us =
        SteamNetworkingUtils()->GetLocalTimestamp() - msg->m_usecTimeReceived;
    return GetTickCount() - (held_us > 0 ? static_cast<u32>(held_us / 1000) : 0u);
}

void XrrNetManager::pull_inbound_messages()
{
    // Ahead of the pull: a held HELLO preceded whatever its connection sent since.
    if (m_is_host)
        xrr_release_held_hellos(lua_state(), *this);
    {
        SteamNetworkingMessage_t* msgs[64];
        int count = m_link.receive_host(msgs, 64);
        for (int i = 0; i < count; ++i)
        {
            auto* msg = msgs[i];
            if (msg->m_cbSize > 0)
            {
                const u8 type_byte = *static_cast<const u8*>(msg->m_pData);
                if (static_cast<XrrMsgType>(type_byte) == XrrMsgType::HELLO)
                {
                    const auto* data = static_cast<const u8*>(msg->m_pData);
                    xr_vector<u8> raw;
                    raw.assign(data, data + msg->m_cbSize);
                    xrr_on_hello_received(lua_state(), msg->m_conn, raw, *this);
                }
                else
                    m_rpc.enqueue(msg->m_conn, msg->m_pData, static_cast<u32>(msg->m_cbSize),
                                  transport_recv_ms(msg));
            }
            msg->Release();
        }
    }

    // Peer: drain fully so join sentinels don't sit behind a backlog.
    for (;;)
    {
        SteamNetworkingMessage_t* msgs[64];
        int count = m_link.receive_peer(msgs, 64);
        for (int i = 0; i < count; ++i)
        {
            const auto* data = static_cast<const u8*>(msgs[i]->m_pData);
            if (!xrr_peer_msg_handled_inline(data, static_cast<u32>(msgs[i]->m_cbSize)))
                m_rpc.enqueue(msgs[i]->m_conn,
                              msgs[i]->m_pData,
                              static_cast<u32>(msgs[i]->m_cbSize),
                              transport_recv_ms(msgs[i]));
            msgs[i]->Release();
        }
        if (count < 64) break;
    }
}

void XrrNetManager::refresh_sched_peer_views()
{
    m_sched_peer_views.clear();
    for (u32 hid : m_dummies.ids())
    {
        CObject* dummy = Level().Objects.net_Find(static_cast<u16>(hid));
        if (!dummy) continue;

        PeerView view;
        view.pos = dummy->Position();
        // Body facing on XZ stands in for camera yaw: the first-person body tracks it.
        Fvector dir = dummy->Direction();
        dir.y = 0.f;
        const float length = dir.magnitude();
        if (length > EPS_S) dir.div(length); else dir.set(0.f, 0.f, 0.f);
        view.fwd = dir;

        view.scoped = xrr_dummy_is_scoped(dummy);
        view.hid    = hid;

        m_sched_peer_views.push_back(view);
    }
}

void XrrNetManager::queue_join_notice(pcstr nick, pcstr stage, pcstr arg)
{
    PendingJoinNotice notice;
    notice.nick  = nick  ? nick  : "";
    notice.stage = stage ? stage : "";
    notice.arg   = arg   ? arg   : "";
    m_pending_join_notices.push_back(std::move(notice));
}

// Hold shroud: seals the live world behind the peer's held load screen off from the player.

extern bool g_bDisableAllInput;   // the flag behind level.disable_input()

void XrrNetManager::shroud_reconcile()
{
    if (xrr_world_entry().behind_load_screen())
    {
        // Every tick: the engine restores master volume when precache ends, and a
        // load-time script may call show_indicators().
        ::Sound->set_master_volume(0.f);
        g_bDisableAllInput = true;
        psActorFlags.set(AF_GODMODE_RT, TRUE);
        if (!xrr_world_entry().shroud_on())
        {
            xrr_world_entry().set_shroud_on(true);
            Msg("[xrRazom] hold shroud ON — input locked, god RT set, sound muted");
        }
        return;
    }
    if (xrr_world_entry().shroud_on())
        shroud_release("flag cleared");
}

void XrrNetManager::shroud_release(pcstr reason)
{
    if (!xrr_world_entry().shroud_on()) return;
    xrr_world_entry().set_shroud_on(false);
    ::Sound->set_master_volume(1.f);
    g_bDisableAllInput = false;
    // Unconditional, as show_indicators() does; the user's g_god is AF_GODMODE, untouched.
    psActorFlags.set(AF_GODMODE_RT, FALSE);
    Msg("[xrRazom] hold shroud OFF (%s)", reason);
}

void XrrNetManager::send_peer_live_if_settled()
{
    if (m_live_sent) return;

    CActor* actor = Actor();
    const bool alive = actor && actor->g_Alive();
    if (m_pending_restore.has_pending() && alive) return;

    if (!xrr_send(m_peer_ctx, XrrMsgType::PEER_LIVE, xr_vector<u8>{})) return;
    m_live_sent = true;
    Msg("[xrRazom] PEER_LIVE sent — world live, gear restore %s",
        alive ? "settled" : "skipped (actor dead)");
}

bool XrrNetManager::send_peer_goodwill(u8 community, u8 kind, s32 value)
{
    // m_live_sent re-arms only when the next world goes live, so on its own it
    // reads "live" through a load window; is_game_loaded() closes that window.
    if (m_is_host || !is_session_active() || !is_game_loaded() || !g_pGameLevel || !m_live_sent)
        return false;

    XrrWriter writer;
    writer.w_u8(1);
    writer.w_u8(community);
    writer.w_u8(kind);
    writer.w_s32(value);
    xrr_send(m_peer_ctx, XrrMsgType::PEER_GOODWILL, writer.buf);
    return true;
}

void XrrNetManager::update(lua_State* L, bool level_frame)
{
    // CLevel::OnFrame runs ahead of CMainMenu::OnFrame in seqFrame, so the menu's call
    // serves only the frames no level is framed in.
    if (m_last_update_frame == Device.dwFrame)
        return;
    m_last_update_frame = Device.dwFrame;

    PROF_EVENT("xrr::update");

    xrr_probe_frame();

    if (service_session(L))
        tick_world(L, level_frame);
    xrr_voice_selftest_tick(*this);
}

// update()'s steps

bool XrrNetManager::service_session(lua_State* L)
{
    sync_lua_session_flags();

    if (!service_session_lifecycle(L))
        return false;

    xrr_probe_zone_begin(XPZ_DISPATCH);
    pull_inbound_messages();
    m_rpc.dispatch_pending_join(L);
    xrr_probe_zone_end(XPZ_DISPATCH);
    return true;
}

void XrrNetManager::tick_world(lua_State* L, bool level_frame)
{
    if (level_frame)
        maybe_host_auto_start(L);

    // is_game_loaded() stays up from the actor's destroy to end_objects.
    const bool live = level_frame && is_game_loaded() && xrr_world_ready();
    if (live)
        check_coop_boot_landing(L);

    if (XrrHost* host = xrr_host())
        tick_host(*host, L, live);
    else if (XrrPeer* peer = xrr_peer())
        tick_peer(*peer, L, live);
}

void XrrNetManager::tick_host(XrrHost& host, lua_State* L, bool live)
{
    if (live)
    {
        replay_deferred_client_ready(L);
        live = is_game_loaded() && xrr_world_ready();
    }

    if (live)
    {
        fire_pending_join_notices(L);
        xrr_probe_zone_begin(XPZ_DISPATCH);
        m_rpc.dispatch_pending(L);
        xrr_probe_zone_end(XPZ_DISPATCH);
        drain_mirror_queues(host);
        xrr_vehicle_host_tick(host);
        xrr_mounted_gun_replay_tick();
        run_host_frame_polls(host, L);
    }

    refresh_host_peer_views(host, live);
    run_host_broadcasts(host, live);
    flush_host_npc_edges(host, live);
    run_host_player_streams(host, live);

    xrr_probe_zone_begin(XPZ_SQUAD);
    XrrSquadSync::host_update(host);
    xrr_probe_zone_end(XPZ_SQUAD);

    update_host_connection_health();

    if (Device.dwTimeGlobal >= xrr_stats().next_log_ms)
        m_mirrors.sample_stats();
    xrr_stats_maybe_log(Device.dwTimeGlobal);

    bool has_peers = !m_players.peers().empty();
    if (!m_had_peers && has_peers)
        xrr_net_unpause_for_multiplayer();
    m_had_peers = has_peers;
}

void XrrNetManager::tick_peer(XrrPeer& peer, lua_State* L, bool live)
{
    // Outside the live gate: the shroud's whole window is the load screen.
    shroud_reconcile();

    if (live)
    {
        replay_deferred_load_level(L);
        // A replayed LOAD_LEVEL leaves this world: nothing below may report it live.
        live = is_game_loaded() && xrr_world_ready();
    }

    if (live)
    {
        m_pending_restore.tick(xrr_player_sync_state());
        send_peer_live_if_settled();
        xrr_probe_zone_begin(XPZ_DISPATCH);
        m_rpc.dispatch_pending(L);
        replay_parked_credits(L);
        xrr_probe_zone_end(XPZ_DISPATCH);
        drain_mirror_queues(peer);
        xrr_vehicle_peer_tick(peer);
        xrr_mounted_gun_replay_tick();
        run_peer_frame_polls(peer, L);
    }

    run_peer_physics(peer, live);
    tick_peer_world_entry(peer, L, live);
    run_peer_player_streams(peer, live);

    XrrPdaSync::update(peer);
    xrr_probe_zone_begin(XPZ_SQUAD);
    XrrSquadSync::peer_update(peer);
    xrr_probe_zone_end(XPZ_SQUAD);

    update_peer_connection_health();

    if (Device.dwTimeGlobal >= xrr_stats().next_log_ms)
        m_mirrors.sample_stats();
    xrr_stats_maybe_log(Device.dwTimeGlobal);
}

// Join trial

// A world cannot be joined in place: it would turn into a peer world, its saves and level
// changes forwarded to the host. So a join asked for from inside one handshakes on a link
// no role predicate reads, and the world is left only once the host has accepted.

// Covers a connect the transport never completes and a HELLO the host holds while its own
// world is being replaced, which it holds for as long as that takes.
static constexpr u32 XRR_JOIN_TRIAL_MS = 60000;

// The tip news_manager.send_tip(actor, text, nil, "nano", 20000) would raise ("nano" has no
// tips_icons row, so its icon is the default), without a round trip through Lua.
static void xrr_join_trial_tip(pcstr text)
{
    xrr_receive_game_news(*CStringTable().translate("st_tip"), text, "ui_iconsTotal_grouping",
                          0, 20000, 0, "pda_tips");
}

static void xrr_join_trial_failed_tip(pcstr token)
{
    string512 text;
    xr_sprintf(text, *CStringTable().translate("st_xrr_join_trial_failed"),
               *CStringTable().translate(token));
    xrr_join_trial_tip(text);
}

bool XrrNetManager::join_trial_refused(pcstr route, u64 host_steam64, pcstr addr_port)
{
    // The world the acceptance ends must be one the player can see and leave: not a load
    // screen, and not a peer boot that has not gone live. Not is_game_loaded() alone: an
    // ended session takes it down for the rest of a world that carries on solo.
    if (!xrr_world_ready() || (is_session_active() && !is_game_loaded()))
    {
        Msg("![xrRazom] %s refused: the world is still loading — no link opened", route);
        xrr_join_trial_tip(*CStringTable().translate("st_xrr_join_world_loading"));
        return true;
    }
    // The host ignores a second HELLO from an id it knows: no close, no answer to end a trial.
    const bool lan = addr_port != nullptr;
    if (lan ? m_link.is_host_address(addr_port) : host_steam64 == m_link.host_steam64())
    {
        Msg("[xrRazom] %s ignored: already in that host's session (%s)", route,
            lan ? addr_port : "the same steam64");
        return true;
    }
    return false;
}

void XrrNetManager::ask_join_from_world(u64 host_steam64, u16 virtual_port)
{
    if (join_trial_refused("Steam join", host_steam64, nullptr))
        return;
    if (!m_join_question_box)
    {
        m_join_question_box = xr_new<CUIMessageBoxEx>();
        m_join_question_box->InitMessageBox("message_box_yes_no");
        m_join_question_box->func_on_ok = CUIWndCallback::void_function(this, &XrrNetManager::on_join_question_yes);
        m_join_question_box->func_on_no = CUIWndCallback::void_function(this, &XrrNetManager::on_join_question_no);
    }
    // A second invitation while the box is up takes the question over.
    m_join_question = { host_steam64, virtual_port };
    m_join_question_box->SetText(*CStringTable().translate("st_xrr_join_trial_confirm"));
    m_join_question_box->ShowDialog(true);
    Msg("[xrRazom] Steam join from inside the world (steam64=%llu): asking first", host_steam64);
}

void XrrNetManager::on_join_question_yes(CUIWindow*, void*)
{
    const JoinQuestion q = m_join_question;
    m_join_question = {};
    if (q.host_steam64)
        start_join_trial("Steam join", q.host_steam64, q.virtual_port, nullptr);
}

void XrrNetManager::on_join_question_no(CUIWindow*, void*)
{
    if (m_join_question.host_steam64)
        Msg("[xrRazom] Steam join declined (steam64=%llu)", m_join_question.host_steam64);
    m_join_question = {};
}

void XrrNetManager::drop_join_question()
{
    if (m_join_question_box && m_join_question_box->IsShown())
        m_join_question_box->HideDialog();
    m_join_question = {};
}

bool XrrNetManager::start_join_trial(pcstr route, u64 host_steam64, u16 virtual_port, pcstr addr_port)
{
    if (join_trial_refused(route, host_steam64, addr_port))
        return false;
    const bool lan = addr_port != nullptr;
    cancel_join_trial("superseded by a new join");

    if (lan ? xrr::transport::mode() == xrr::transport::Mode::None : !xrr::transport::has_p2p())
    {
        Msg("![xrRazom] %s: no %s transport this run — no link opened", route, lan ? "LAN" : "P2P");
        xrr_join_trial_failed_tip("ui_xrr_connection_failed");
        return false;
    }
    if (!(lan ? m_link.start_trial_lan(addr_port) : m_link.start_trial_steam(host_steam64, virtual_port)))
    {
        xrr_join_trial_failed_tip("ui_xrr_connection_failed");
        return false;
    }

    m_join_trial.active      = true;
    m_join_trial.deadline_ms = GetTickCount() + XRR_JOIN_TRIAL_MS;
    Msg("[xrRazom] join trial (%s): handshaking from inside the world (%s) — it stays as it is "
        "until the host accepts", route, Level().name().c_str());
    xrr_join_trial_tip(*CStringTable().translate("st_xrr_join_trial_connecting"));
    return true;
}

void XrrNetManager::cancel_join_trial(pcstr why)
{
    if (!m_join_trial.active) return;
    Msg("[xrRazom] join trial cancelled: %s", why);
    m_link.close_trial("join trial cancelled");
    m_join_trial = {};
}

void XrrNetManager::fail_join_trial(const xr_string& reason)
{
    const pcstr token = 0 == strncmp(reason.c_str(), "ui_xrr_", 7) ? reason.c_str()
                                                                    : "ui_xrr_connection_failed";
    Msg("![xrRazom] join trial failed (%s): %s", reason.c_str(),
        m_join_trial.accepted ? "after the host accepted, the world already left"
                              : "the world is kept");
    // Past the acceptance the world is gone: only the menu can say why.
    if (m_join_trial.accepted)
        m_pending_error = token;
    else
        xrr_join_trial_failed_tip(token);
    m_join_trial = {};
}

void XrrNetManager::service_join_trial()
{
    if (!m_join_trial.active) return;

    xr_string reason;
    xr_vector<xr_vector<u8>> salvaged;
    if (m_link.take_trial_lost(reason, salvaged))
    {
        for (const xr_vector<u8>& raw : salvaged)
            xrr_peer_msg_handled_inline(raw.data(), (u32)raw.size());
        fail_join_trial(reason);
        return;
    }

    if (!m_join_trial.accepted)
    {
        // MCM_AUTHORITY is the first message of an accepted join; anything earlier is an
        // unreliable send, dropped. Pulled one at a time, so what follows stays queued on the
        // connection for receive_peer once it is adopted.
        SteamNetworkingMessage_t* msg = nullptr;
        while (!m_join_trial.accepted && m_link.receive_trial(&msg, 1) == 1)
        {
            const auto* data = static_cast<const u8*>(msg->m_pData);
            const u32   size = static_cast<u32>(msg->m_cbSize);
            if (size && static_cast<XrrMsgType>(data[0]) == XrrMsgType::MCM_AUTHORITY)
            {
                m_join_trial.acceptance        = XrrRawMessage{ msg->m_conn };
                m_join_trial.acceptance.data.assign(data, data + size);
                m_join_trial.acceptance.recv_ms = transport_recv_ms(msg);
                m_join_trial.accepted          = true;
            }
            else if (size && !xrr_peer_msg_handled_inline(data, size))
                Msg("[xrRazom] join trial: message type %u ahead of the acceptance dropped", u32(data[0]));
            msg->Release();
        }

        if (!m_join_trial.accepted)
        {
            if (static_cast<s32>(GetTickCount() - m_join_trial.deadline_ms) >= 0)
            {
                m_link.close_trial("join trial timed out");
                fail_join_trial("the host did not answer in time");
            }
            return;
        }
        Msg("[xrRazom] join trial: the host accepted — leaving this world");
        // Our own peers are sent home, or our own host is left, while the world still stands.
        if (is_session_active())
            end_session();
        if (g_pGameLevel)
            Console->Execute("disconnect");
        return;
    }

    // Execute only defers the disconnect to the event pump; the menu's tick finds no level.
    if (g_pGameLevel) return;
    if (!m_link.adopt_trial()) return;   // lost in the hand-off: the next tick reports it

    Msg("[xrRazom] join trial: at the main menu — the trial link is now the session's");
    enter_session(/*as_host=*/false, m_link.is_lan() ? "ui_xrr_presence_joined_lan"
                                                      : "ui_xrr_presence_joined");
    // Ahead of everything receive_peer pulls from the same connection.
    const XrrRawMessage& acc = m_join_trial.acceptance;
    m_rpc.enqueue(acc.sender, acc.data.data(), (u32)acc.data.size(), acc.recv_ms);
    m_join_trial = {};
}

bool XrrNetManager::service_session_lifecycle(lua_State* L)
{
    m_link.drain_accepts(m_is_host);
    drain_pending_disconnects(L);

    // Ahead of the session drains below: an acceptance can end this process's session.
    service_join_trial();

    const u64 sid = m_link.take_steam_join();
    if (sid && g_pGameLevel)
        ask_join_from_world(sid, 0);
    else if (sid)
    {
        if (m_is_host || m_link.is_peer_connected())
        {
            Msg("[xrRazom] Steam join ignored: session already active (steam64=%llu)", sid);
        }
        else
        {
            Msg("[xrRazom] Steam overlay join → join_host(steam64=%llu)", sid);
            join_host(sid);
        }
    }

    // L first: take_client_connected consumes the flag.
    if (L && m_link.take_client_connected())
    {
        sync_lua_session_flags();
        lua_pushboolean(L, false);
        xrr_lua_call_safe(L, "OnConnected", 1);
    }

    if (m_pending_session_reset)
    {
        m_pending_session_reset = false;
        end_session();
        return false;
    }

    xr_string close_reason;
    if (m_link.take_session_lost(close_reason))
    {
        bool was_connecting = !m_is_host && !is_game_loaded();

        Msg("[xrRazom] session lost — running end_session on main thread (reason: %s)", close_reason.c_str());
        end_session();

        // m_pending_error is the only channel to a peer still at the menu. Mid-game, a
        // close the host named with a string-table token says why; anything else is
        // the transport's own text, shown as the generic loss.
        const bool host_named = 0 == strncmp(close_reason.c_str(), "ui_xrr_", 7);
        if (was_connecting)
        {
            if (!close_reason.empty())
                m_pending_error = close_reason;
        }
        else
            m_pending_error = host_named ? close_reason : "ui_xrr_connection_lost";

        if (lua_State* live = lua_state())
        {
            lua_pushstring(live, close_reason.c_str());
            xrr_lua_call_safe(live, "OnSessionLost", 1);
        }
        return false;
    }

    return true;
}

// Off the engine tick: actor_on_first_update can be skipped by a load race. The
// attempt latch re-arms only on net_Spawn, never in end_session, or a peer dropped
// mid-game would auto-host against its own reconnect.
void XrrNetManager::maybe_host_auto_start(lua_State* L)
{
    // Not under a pause: enter_session forces always-active, after which only the ESC
    // menu would release a pause taken during the load.
    if (xrr_world_entry().host_auto_attempted() || !xrr_world_ready() || Device.Paused()
        || 0 == xr_strcmp("fake_start", Level().name().c_str()))
        return;

    xrr_world_entry().mark_host_auto_attempted();
    if (host_session_intended())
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

// fake_start with no session after a co-op boot: end_session ran mid-build. fake_start
// is also a vanilla transient, hence the boot latch.
void XrrNetManager::check_coop_boot_landing(lua_State* L)
{
    if (m_is_host || !xrr_world_entry().consume_coop_boot_latch()) return;

    if (!m_link.is_peer_connected()
        && 0 == xr_strcmp("fake_start", Level().name().c_str()))
    {
        Msg("! [xrRazom] co-op rejoin boot finished in fake_start with no session — "
            "the session died mid-load; returning to the main menu");
        // A target this boot never reached would relocate the next boot's actor.
        m_pending_join.clear();
        if (L) xrr_lua_call_safe(L, "OnCoopBootLost", 0);
    }
}

void XrrNetManager::replay_deferred_client_ready(lua_State* L)
{
    if (!xrr_host_transition().has_deferred_client_ready()) return;
    if (!xrr_item_mdata_ready() || xrr_test_holds_client_ready()) return;

    xr_vector<XrrRawMessage> ready_backlog;
    xrr_host_transition().take_deferred_client_ready(ready_backlog);
    Msg("[xrRazom] HOST: replaying %u deferred CLIENT_READY / PEER_LIVE (host ready)",
        (u32)ready_backlog.size());
    for (auto& msg : ready_backlog)
    {
        // A departed sender would be re-marked ready, or served a join.
        if (m_players.netid_by_conn(msg.sender) == 0)
        {
            Msg("[xrRazom] HOST: dropping deferred message 0x%02X from stale conn=%u",
                (u32)msg.data[0], (u32)msg.sender);
            continue;
        }
        m_rpc.dispatch_one(L, msg.sender, msg.data);
    }
}

// Only the newest held LOAD_LEVEL replays, with what followed it: earlier ones
// name levels the host already left.
void XrrNetManager::replay_deferred_load_level(lua_State* L)
{
    if (!L || !xrr_world_entry().has_deferred_load_level()) return;

    xr_vector<XrrRawMessage> pending;
    xrr_world_entry().take_deferred_load_level(pending);

    size_t pick = 0;
    for (size_t i = pending.size(); i-- > 0; )
        if (!pending[i].data.empty()
            && static_cast<XrrMsgType>(pending[i].data[0]) == XrrMsgType::LOAD_LEVEL)
        {
            pick = i;
            break;
        }
    Msg("[xrRazom] replaying deferred LOAD_LEVEL #%u of %u held (world live) — "
        "%u superseded entries dropped",
        (u32)pick + 1, (u32)pending.size(), (u32)pick);
    for (size_t i = pick; i < pending.size(); ++i)
        m_rpc.dispatch_one(L, pending[i].sender, pending[i].data, 0, pending[i].seq);
}

void XrrNetManager::fire_pending_join_notices(lua_State* L)
{
    if (!L || m_pending_join_notices.empty()) return;

    xr_vector<PendingJoinNotice> notices;
    notices.swap(m_pending_join_notices);
    for (const PendingJoinNotice& notice : notices)
    {
        lua_pushstring(L, notice.nick.c_str());
        lua_pushstring(L, notice.stage.c_str());
        lua_pushstring(L, notice.arg.c_str());
        xrr_lua_call_safe(L, "OnJoinNotice", 3);
    }
}

template <class Role>
void XrrNetManager::drain_mirror_queues(Role& role)
{
    PROF_EVENT("xrr::drains");
    xrr_probe_zone_begin(XPZ_DRAINS);
    m_mirrors.drain_pending_mirror_spawns(
        *this, m_online_bulk.inbound_source_netid(),
        [this](u64 netid, u16 id) { register_player_dummy(netid, id); });
    m_mirrors.drain_pending_mirror_setups(*this);
    m_mirrors.drain_spawned_script_anims();
    // Before slot activations: a weapon change resolved here queues one.
    m_mirrors.drain_pending_weapon_changes();
    m_mirrors.drain_pending_slot_activations();
    m_mirrors.drain_pending_grenades(role);
    xrr_probe_zone_end(XPZ_DRAINS);
}

void XrrNetManager::run_host_frame_polls(XrrHost& host, lua_State* L)
{
    PROF_EVENT("xrr::polls");
    xrr_probe_zone_begin(XPZ_POLLS);
    // First: the reply and fact senders below must see this frame's creations announced.
    xrr_creation_rows_host_tick();
    xrr::squadrows::host_flush(host);
    // A peerless host has no receivers; a join re-seeds via send_full/send_equipped.
    if (!m_players.peers().empty())
        xrr_player_sync_host_poll_equipped(host);
    xrr_tick_container_suppression();
    xrr_tick_container_refresh();
    xrr_tick_deferred_box_send();
    xrr_tick_deferred_trader_ready(host);
    xrr_tick_pending_news(host);
    xrr_disguise_host_tick(host);
    xrr_relation_sync_flush_tick(host);
    xrr_peer_progress_delta_tick(host);
    xrr_tick_pending_item_props();
    xrr_tick_possession(host);
    xrr_item_facts_host_tick(host);
    xrr::worldseed::host_tick(host);
    xrr_npc_lock_tick();
    xrr_host_trade_lock_tick(host);
    xrr_wounded_host_frame(host);
    xrr_emote_frame();
    xrr_tag_update();
    xrr_map_focus_host_update(host);
    xrr_world_mdata_tick(host, L);
    xrr_voice_tick(host);
    xrr_join_autosave_tick();
    xrr_probe_zone_end(XPZ_POLLS);
}

// Outside dispatch_pending, as the actor-state replay is: dispatch_one overwrites the
// sequence of the message being dispatched.
void XrrNetManager::replay_parked_credits(lua_State* L)
{
    XrrWorldEntry& entry = xrr_world_entry();
    if (!entry.progress_restored() || entry.parked_credits() == 0) return;
    xr_vector<XrrRawMessage> parked;
    entry.take_parked_credits(parked);
    for (const XrrRawMessage& msg : parked)
        m_rpc.dispatch_one(L, msg.sender, msg.data, msg.recv_ms);
    Msg("[xrRazom][credit] replayed %u parked credits after the restore", (u32)parked.size());
}

void XrrNetManager::run_peer_frame_polls(XrrPeer& peer, lua_State* L)
{
    PROF_EVENT("xrr::polls");
    xrr_probe_zone_begin(XPZ_POLLS);
    xrr::squadrows::peer_tick();
    xrr_player_sync_peer_poll_equipped(peer);
    xrr_player_quickslots_poll(peer);
    xrr_peer_progress_poll(peer);
    xrr_tick_gravi_waves();
    xrr_tick_container_suppression();
    xrr_tick_container_refresh();
    xrr_tick_intent_takes(peer);
    xrr_tick_intent_drops(peer);
    xrr_tick_window_creates(peer);
    xrr_tick_pending_item_props();
    xrr_item_facts_peer_tick();
    xrr_tick_pending_explosions();
    xrr_world_objects_tick();
    xrr::worldseed::peer_tick();
    xrr_peer_trade_lock_tick(peer);
    xrr_tick_trade_open();
    xrr_wounded_peer_frame(peer);
    xrr_emote_frame();
    xrr_tag_update();
    xrr_map_focus_peer_update(peer);
    xrr_peer_pstor_tick(peer, L);
    xrr_peer_mdata_tick(peer, L);
    xrr_voice_tick(peer);
    xrr_probe_zone_end(XPZ_POLLS);
}

void XrrNetManager::refresh_host_peer_views(XrrHost& host, bool game_live)
{
    if (game_live && !m_players.peers().empty())
    {
        PROF_EVENT("xrr::crow");
        xrr_probe_zone_begin(XPZ_CROW);
        refresh_sched_peer_views();
        xrr_crow_set_rebuild(host);
        xrr_probe_zone_end(XPZ_CROW);
    }
    else
    {
        m_sched_peer_views.clear();
        xrr_crow_set_clear();
    }
}

void XrrNetManager::run_host_broadcasts(XrrHost& host, bool game_live)
{
    if (!game_live || m_players.peers().empty()) return;

    PROF_EVENT("xrr::broadcast");
    xrr_probe_zone_begin(XPZ_BROADCAST);
    m_ai_broadcast.on_host_tick(host, Device.dwTimeDelta);
    m_phys_broadcast.on_host_tick(host, Device.dwTimeDelta);
    m_corpse_broadcast.on_host_tick(host, Device.dwTimeDelta);
    xrr_artifact_pos_host_tick(host, Device.dwTimeDelta);
    xrr_heli_host_tick(host, Device.dwTimeDelta);
    xrr_mounted_gun_host_tick(host, Device.dwTimeDelta);
    xrr_level_music_host_tick(host);
    xrr_probe_zone_end(XPZ_BROADCAST);
}

void XrrNetManager::flush_host_npc_edges(XrrHost& host, bool game_live)
{
    if (!game_live || m_players.peers().empty()) return;

    PROF_EVENT("xrr::npc_edges");
    xrr_probe_zone_begin(XPZ_PLAYER_SYNC);
    // Edges before shells: a same-tick draw-and-fire must arrive in that order,
    // or the peer fires the first shots from the old weapon.
    m_ai_broadcast.flush_edges(host);
    m_ai_broadcast.flush_npc_shots(host);
    xrr_probe_zone_end(XPZ_PLAYER_SYNC);
}

void XrrNetManager::run_peer_physics(XrrPeer& peer, bool game_live)
{
    if (!game_live) return;

    PROF_EVENT("xrr::peer_physics");
    xrr_probe_zone_begin(XPZ_PLAYER_SYNC);
    m_phys_broadcast.on_peer_tick(Device.dwTimeDelta);
    m_corpse_broadcast.on_peer_tick(peer);
    xrr_mounted_gun_peer_tick(peer, Device.dwTimeDelta);
    xrr_probe_zone_end(XPZ_PLAYER_SYNC);
}

void XrrNetManager::tick_peer_world_entry(XrrPeer& peer, lua_State* L, bool game_live)
{
    if (game_live && !xrr_world_entry().behind_load_screen())
        xrr_peer_mdata_fire_if_ready(peer, L);

    // Joined dead: the actor spawns alive (a dead world-create hangs the load
    // screen) and dies here through the ordinary Die() path. last_alive waits
    // until peers have seen a standing avatar for the death edge to kill.
    if (xrr_world_entry().join_died() && game_live
        && !xrr_world_entry().behind_load_screen()
        && xrr_player_sync_state().last_alive)
    {
        CActor* actor = Actor();
        if (actor && actor->g_Alive())
        {
            xrr_world_entry().set_join_died(false);
            actor->SetfHealth(0.f);
            Msg("[xrRazom] joined dead — actor killed at world-live; "
                "engine death sequence takes over");
        }
    }
}

void XrrNetManager::run_host_player_streams(XrrHost& host, bool game_live)
{
    PROF_EVENT("xrr::player_sync");
    // A peerless host skips it; a later joiner learns alive/dead from the snapshot.
    if (game_live && !m_players.peers().empty())
    {
        xrr_probe_zone_begin(XPZ_PLAYER_SYNC);
        xrr_player_sync_host_tick(host);
        xrr_probe_zone_end(XPZ_PLAYER_SYNC);
    }

    // Not peer-gated: an unflushed count would burst-replay on the first join.
    if (game_live)
    {
        xrr_probe_zone_begin(XPZ_PLAYER_SYNC);
        const xr_vector<u8> shots = take_actor_shots();
        if (!shots.empty())
            xrr_send(host, XrrMsgType::ACTOR_SHOTS, shots);
        xrr_probe_zone_end(XPZ_PLAYER_SYNC);
    }

    // Peerless too, or the parts resync banks up for the first join.
    if (game_live)
    {
        xrr_probe_zone_begin(XPZ_PLAYER_SYNC);
        xrr_parts_resync_host_tick(host);
        xrr_probe_zone_end(XPZ_PLAYER_SYNC);
    }
}

void XrrNetManager::run_peer_player_streams(XrrPeer& peer, bool game_live)
{
    PROF_EVENT("xrr::player_sync");
    // Not during the load-screen hold: the actor isn't placed yet.
    if (game_live && !xrr_world_entry().behind_load_screen())
    {
        xrr_probe_zone_begin(XPZ_PLAYER_SYNC);
        xrr_player_sync_peer_tick(peer);
        xrr_probe_zone_end(XPZ_PLAYER_SYNC);
    }

    if (game_live)
    {
        xrr_probe_zone_begin(XPZ_PLAYER_SYNC);
        const xr_vector<u8> shots = take_actor_shots();
        if (!shots.empty())
            xrr_send(peer, XrrMsgType::ACTOR_SHOTS, shots);
        xrr_player_inventory_tick(peer);
        xrr_parts_resync_peer_tick(peer);
        xrr_probe_zone_end(XPZ_PLAYER_SYNC);
    }
}

// In-game only: the silence check assumes the remote streams continuously,
// and join/load has legitimate quiet gaps.
bool XrrNetManager::connection_health_due()
{
    if (!xrr::nethealth::try_consume_window(Device.dwTimeGlobal)) return false;
    if (is_game_loaded() && xrr_world_ready()) return true;
    xrr::nethealth::evaluate({});  // empty clears the indicator
    return false;
}

void XrrNetManager::update_host_connection_health()
{
    if (!connection_health_due()) return;

    xr_vector<xrr::nethealth::WatchedConn> conns;
    // Before CLIENT_READY a link carries only keepalives, which would trip the stall.
    for (const auto& info : m_players.peers())
        if (info.conn != k_HSteamNetConnection_Invalid && m_players.is_ready(info.netid))
            conns.push_back({ info.conn, info.nickname.c_str() });
    xrr::nethealth::evaluate(conns);
}

void XrrNetManager::update_peer_connection_health()
{
    if (!connection_health_due()) return;

    xr_vector<xrr::nethealth::WatchedConn> conns;
    conns.push_back({ m_link.host_conn(), nullptr });
    xrr::nethealth::evaluate(conns);
}

lua_State* XrrNetManager::lua_state() const
{
    return ai().script_engine().lua();
}

bool XrrNetManager::is_peering() const
{
    return (is_session_active() && !is_host()) || xrr_peer_world();
}

void XrrNetManager::sync_lua_session_flags(bool force)
{
    const bool active  = is_session_active();
    const bool hosting = is_listening();
    const bool peering = is_peering();
    const u32  peers   = static_cast<u32>(m_dummies.ids().size());
    // From Opened: a mod's actor_on_first_update listener must read true.
    const bool game_loaded = actor_state_open();
    if (!force && active == m_lua_flags.active && hosting == m_lua_flags.hosting
        && peering == m_lua_flags.peering && peers == m_lua_flags.peers
        && game_loaded == m_lua_flags.game_loaded)
        return;
    lua_State* L = lua_state();
    if (!L) return;
    m_lua_flags.active      = active;
    m_lua_flags.hosting     = hosting;
    m_lua_flags.peering     = peering;
    m_lua_flags.peers       = peers;
    m_lua_flags.game_loaded = game_loaded;
    lua_pushboolean(L, active);
    lua_setglobal(L, "XrrSessionActive");
    lua_pushboolean(L, hosting);
    lua_setglobal(L, "XrrHosting");
    lua_pushboolean(L, peering);
    lua_setglobal(L, "XrrPeering");
    lua_pushboolean(L, !peering);
    lua_setglobal(L, "XrrOwnsWorld");
    lua_pushinteger(L, static_cast<lua_Integer>(peers));
    lua_setglobal(L, "XrrPeerCount");
    lua_pushboolean(L, game_loaded);
    lua_setglobal(L, "GameLoaded");
}

void XrrNetManager::tick()
{
    // Called from a world ahead of CLevel::OnFrame, it would spend the frame's update
    // with no live world tick.
    if (g_pGameLevel && g_pGameLevel->bReady) return;
    lua_State* L = lua_state();
    if (L) update(L, false);
}

void XrrNetManager::pump_join_flow(lua_State* L)
{
    pull_inbound_messages();
    m_rpc.dispatch_pending_join(L);
}

bool XrrNetManager::poll_boot_message(XrrMsgType& type, xr_vector<u8>& payload)
{
    pull_inbound_messages();

    xr_vector<XrrRawMessage> cut;
    m_rpc.take_boot_cut(cut);
    for (const XrrRawMessage& msg : cut)
    {
        XrrReader rd(msg.data.data() + 1, msg.data.size() - 1);
        xrr::worldrows::peer_handle(rd, msg.recv_ms);
    }

    return m_rpc.peek_boot_message(type, payload);
}

// Player dummies

void XrrNetManager::register_player_dummy(u64 peer_netid, u16 id)
{
    m_dummies.add(peer_netid, id);

    // A deferred or failed spawn leaves no owner — see set_draw_player_marks.
    if (g_pGameLevel && m_show_marks)
    {
        const CALifeSimulator* ca = ai().get_alife();
        if (ca && ca->objects().object(id, true))
            if (CMapLocation* ml = Level().MapManager().AddMapLocation("xrr_player_location", id))
            {
                ml->SetHint(xrr_lookup_dummy_name(id));
                ml->SetSpotColor(xrr_player_color(peer_netid));
            }
    }

    Msg("[xrRazom][player-sync] register dummy peer=%llu id=%u", peer_netid, id);
}

void XrrNetManager::release_player_dummy(u64 peer_netid)
{
    const u16 id = m_dummies.remove(peer_netid);

    if (id != u16(-1))
    {
        m_mirrors.remove(id);
        if (g_pGameLevel)
            Level().MapManager().RemoveMapLocation("xrr_player_location", id);
    }

    xrr_wounded_on_peer_left(peer_netid);
    xrr_voice_on_peer_left(peer_netid);

    Msg("[xrRazom][player-sync] release dummy peer=%llu", peer_netid);
}

bool XrrNetManager::any_peer_proxy_beyond(float radius) const
{
    if (!g_pGameLevel) return false;
    CObject* actor = Level().CurrentEntity();
    if (!actor) return false;

    const float r_sq = radius * radius;
    for (u16 id : m_dummies.ids())
    {
        CObject* proxy = Level().Objects.net_Find(id);
        if (!proxy) continue;
        if (actor->Position().distance_to_sqr(proxy->Position()) > r_sq)
            return true;
    }
    return false;
}

// Routing

const xr_vector<HSteamNetConnection>& XrrNetManager::ready_conns(
    HSteamNetConnection exclude, XrrReach reach)
{
    static xr_vector<HSteamNetConnection> conns;
    conns.clear();
    for (const auto& info : m_players.peers())
    {
        // An invalid `exclude` excludes nothing; an invalid peer conn stays listed
        // so the fan-out reports it as a failed send.
        if (info.departing) continue;
        if (exclude != k_HSteamNetConnection_Invalid && info.conn == exclude) continue;
        if (reach == XrrReach::Ready && !m_players.is_ready(info.netid)) continue;
        if (reach == XrrReach::World && !m_players.is_world_reachable(info.netid)) continue;
        conns.push_back(info.conn);
    }
    return conns;
}

xr_vector<u8> XrrNetManager::take_actor_shots()
{
    if (m_pending_actor_shots == 0) return {};
    const u8 shells = m_pending_actor_shots > 255u ? u8(255)
                                                   : static_cast<u8>(m_pending_actor_shots);
    m_pending_actor_shots = 0;

    XrrWriter writer;
    writer.w_u64(get_my_snetid());
    writer.w_u8(shells);
    writer.w_vec3(m_actor_shot_pos);
    writer.w_vec3(m_actor_shot_dir);
    return std::move(writer.buf);
}

// Sleep coordination

void XrrNetManager::rpc_sleep_request(u8 hours)
{
    if (is_host()) return;
    XrrWriter writer;
    writer.w_u8(hours);
    xrr_send(m_peer_ctx, XrrMsgType::SLEEP_REQUEST, writer.buf);
}

void XrrNetManager::rpc_sleep_begin(u8 hours)
{
    if (!is_host()) return;
    XrrWriter writer;
    writer.w_u8(hours);
    xrr_send(m_host_ctx, XrrMsgType::SLEEP_BEGIN, writer.buf);
}

// Peer-delegated save/load

static constexpr u32 PEER_SAVE_LOAD_COOLDOWN_MS = 3000;

bool XrrNetManager::check_peer_save_load_cooldown() const
{
    return m_peer_save_load_cooldown_ms == 0
        || (Device.dwTimeGlobal - m_peer_save_load_cooldown_ms) >= PEER_SAVE_LOAD_COOLDOWN_MS;
}

void XrrNetManager::stamp_peer_save_load_cooldown()
{
    m_peer_save_load_cooldown_ms = Device.dwTimeGlobal;
}

void XrrNetManager::send_peer_quicksave_request()
{
    xrr_send(m_peer_ctx, XrrMsgType::PEER_QUICKSAVE_REQUEST, xr_vector<u8>{});
}

void XrrNetManager::send_peer_load_last_save_request()
{
    xrr_send(m_peer_ctx, XrrMsgType::PEER_LOAD_LAST_SAVE_REQUEST, xr_vector<u8>{});
}

void XrrNetManager::broadcast_game_saved(pcstr save_name)
{
    if (!m_is_host) return;
    XrrWriter writer;
    writer.w_str(save_name);
    xrr_send(m_host_ctx, XrrMsgType::HOST_GAME_SAVED, writer.buf);
}

bool XrrNetManager::is_join_complete() const noexcept
{
    if (!is_session_active()) return true;
    if (m_is_host)            return true;
    return xrr_world_entry().joined();
}

bool XrrNetManager::world_sync_ready() const noexcept
{
    return xrr_world_entry().bulk_landed() && !m_mirrors.has_pending_spawns();
}

// Hosting / joining

// Without g_always_active the engine pauses on focus loss, freezing that side of
// the session. Does nothing in exclusive fullscreen (g_screenmode == 2).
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

void XrrNetManager::enter_session(bool as_host, pcstr presence_id)
{
    m_is_host = as_host;
    // Every peer join enters here: from the menu, the overlay, a cold-start +connect, a trial hand-off.
    m_awaiting_host = !as_host;
    if (as_host && xrr_setting(XRR_SET_SKIP_MOD_CHECK))
        Msg("![xrRazom] UNSUPPORTED SESSION: xrr_skip_mod_check is on — peers with a "
            "different mod set will be admitted; no support for reports from this run");
    XrrPdaSync::on_session_start(as_host);
    xrr_force_always_active();
    sync_lua_session_flags(true);

    // "status" is shown verbatim, so friends read it in this player's language.
    if (auto* friends = SteamFriends())
        friends->SetRichPresence("status",
            xr_ToUTF8(CStringTable().translate(presence_id).c_str(), k_cchMaxRichPresenceValueLength - 1));
}

void XrrNetManager::start_host(u16 virtual_port)
{
    if (!xrr::transport::has_p2p())
    {
        Msg("![xrRazom] start_host: P2P unavailable in current transport (mode=%d) — use start_host_lan",
            (int)xrr::transport::mode());
        return;
    }
    if (!m_link.open_listen_steam(virtual_port))
        return;
    enter_session(/*as_host=*/true, "ui_xrr_presence_hosting");
    xrr::idspace::log_high_water("host session start (steam)");
    xrr::idspace::host_reserve_wire_sentinels("session start");

    // Only a Steam-hosted session is joinable from the overlay.
    if (auto* friends = SteamFriends())
    {
        char buf[64];
        snprintf(buf, sizeof(buf), "+connect %llu",
                 static_cast<unsigned long long>(get_my_snetid()));
        friends->SetRichPresence("connect", buf);
    }
}

bool XrrNetManager::join_host(u64 host_steam64, u16 virtual_port)
{
    if (g_pGameLevel)
    {
        ask_join_from_world(host_steam64, virtual_port);
        return false;
    }
    cancel_join_trial("superseded by a join from the menu");
    if (!xrr::transport::has_p2p())
    {
        Msg("![xrRazom] join_host: P2P unavailable in current transport (mode=%d) — use join_host_lan",
            (int)xrr::transport::mode());
        return false;
    }
    // Without a handle nothing may be armed: a forced always-active flag with no
    // session to restore it would reach cfg_save.
    if (!m_link.connect_steam(host_steam64, virtual_port))
        return false;

    enter_session(/*as_host=*/false, "ui_xrr_presence_joined");
    return true;
}

void XrrNetManager::start_host_lan(u16 port)
{
    if (xrr::transport::mode() == xrr::transport::Mode::None)
    {
        Msg("![xrRazom] start_host_lan: no transport available — co-op disabled this run");
        return;
    }
    if (!m_link.open_listen_lan(port))
        return;
    enter_session(/*as_host=*/true, "ui_xrr_presence_hosting_lan");
    xrr::idspace::log_high_water("host session start (lan)");
    xrr::idspace::host_reserve_wire_sentinels("session start");
}

bool XrrNetManager::join_host_lan(pcstr addr_port)
{
    if (g_pGameLevel)
    {
        start_join_trial("join_host_lan", 0, 0, addr_port);
        return false;
    }
    cancel_join_trial("superseded by a join from the menu");
    if (xrr::transport::mode() == xrr::transport::Mode::None)
    {
        Msg("![xrRazom] join_host_lan: no transport available — co-op disabled this run");
        return false;
    }
    // A failed connect leaves the LAN identity unlatched: self_id() stays the Steam id.
    if (!m_link.connect_lan(addr_port))
        return false;

    enter_session(/*as_host=*/false, "ui_xrr_presence_joined_lan");
    return true;
}

int XrrNetManager::start_host_auto(u16 port, bool want_steam)
{
    const bool steam_host = want_steam && xrr::transport::has_p2p();
    if (steam_host)
    {
        // A Steam virtual port is a logical channel, not the LAN port; overlay
        // joins connect on 0 and the two must match.
        start_host(0);
    }
    else
    {
        if (want_steam)
            Msg("![xrRazom] Steam host requested but Steam not available — launching LAN host on port %u", port);
        start_host_lan(port);
    }
    if (!m_is_host) return 0;

    if (lua_State* L = ai().script_engine().lua())
    {
        lua_pushboolean(L, true);
        xrr_lua_call_safe(L, "OnConnected", 1);
    }
    return steam_host ? 2 : 1;
}

void XrrNetManager::end_session()
{
    // A repeat call would run the peer-only branches with m_is_host already false,
    // wiping the host's authored MCM map, and fire OnSessionEnd twice.
    if (!is_session_active() && !m_link.has_lost_link())
        return;

    Msg("[xrRazom] end_session: is_host=%d is_lan=%d client_connected=%d",
        m_is_host, m_link.is_lan(), m_link.is_peer_connected());

    // Salvage handshake diagnostics from a remote-closed connection before the
    // teardown discards the inbound queues.
    xr_vector<xr_vector<u8>> salvaged;
    m_link.drain_lost_connection(salvaged);
    for (const xr_vector<u8>& raw : salvaged)
        xrr_peer_msg_handled_inline(raw.data(), (u32)raw.size());

    lua_State* const L = lua_state();

    send_final_peer_reports(L);
    notify_and_close_peer_links(L);
    reset_session_flags();
    // After the role is cleared: the level steps run as for a solo world that goes on.
    end_world("session end", "session end");
    reset_session_modules();
    reset_owned_subsystems();
    sync_lua_session_flags(true);

    // Unordered per-module resets; ones with an ordering constraint live in the steps above.
    xrr_player_sync_reset();
    xrr_lifetime_end(XrrLifetime::Session);
}

// end_session()'s steps

void XrrNetManager::send_final_peer_reports(lua_State* L)
{
    if (!m_is_host)
    {
        xrr_peer_pstor_flush(m_peer_ctx, L, "session end");
        // The last boundary: a skip here is an error.
        xrr_peer_mdata_send(m_peer_ctx, L, "session end", true /* final boundary */);
    }
    // The periodic reports' last window. Their collectors read db.actor; without an actor
    // they would ship defaults. Actor() itself needs the level: a menu-side end has none.
    if (!m_is_host && L && g_pGameLevel && g_pGameLevel->bReady && Actor())
        xrr_peer_reports_final_flush(L);

    // A later session in the same world mints its own stand-in.
    xrr_proxy_drop_host_actor_wire_id("session end");
    xrr_dump_possession_telemetry("session end");
}

void XrrNetManager::notify_and_close_peer_links(lua_State* L)
{
    xr_vector<HSteamNetConnection> conns;
    if (m_is_host)
        for (const auto& info : m_players.peers())
            conns.push_back(info.conn);

    if (!conns.empty())
    {
        // Not xr_vector<u8>{0}: xr_vector has no initializer_list ctor, so that
        // brace picks the size ctor and sends an EMPTY payload.
        XrrWriter writer;
        writer.w_u8(0);   // reason: host ended the session normally
        XrrRpcDispatcher::broadcast_reliable(conns, XrrMsgType::SESSION_RESET, writer.buf);
        Msg("[xrRazom] SESSION_RESET sent to %u peers", (u32)conns.size());
    }

    if (auto* friends = SteamFriends())
        friends->ClearRichPresence();

    // Before the teardown, while alife and level objects are still valid.
    if (L)
        xrr_lua_call_safe(L, "OnSessionEnd", 0);

    // Peer only: the received MCM overlay dies with the session, but a host's
    // map is its own authored config.
    if (!m_is_host)
        XrrMcmSync::end_session();

    m_link.close_session(m_is_host, conns);
}

void XrrNetManager::reset_session_flags()
{
    // Mirrors and avatars are left to end_objects: releasing them here
    // empties m_mirrors a frame before GE_DESTROY lands, un-gating live CObjects (CTD).
    xrr_clear_monster_ability_state();
    xrr_restore_always_active();
    leave_live_world("session end");
    m_pending_join.clear();
    m_is_host       = false;
    m_had_peers     = false;
    m_awaiting_host = false;
    m_host_directed_level_change = false;
    m_peer_chain_window = false;
    m_pending_actor_shots = 0;
    // update(), whose reconcile would lift the shroud, may never run again.
    shroud_release("session teardown");
    xrr_world_entry_end_session();
    m_pending_join_notices.clear();
}

// Module resets that must run before the maps are cleared; the rest end end_session.
void XrrNetManager::reset_session_modules()
{
    xrr::idspace::host_free_all_leases();
    xrr_drop_all_gear_reservations();
    xrr_possession_end_session();
    xrr::idspace::peer_clear_lease_pool("session end");
    xrr::idspace::peer_drop_stashed_lease();
    xrr::worldseed::peer_drop_pending();
    xrr::squadrows::peer_clear();
    xrr_world_rows_end_session();
    XrrPdaSync::on_session_end();
    XrrSquadSync::end_session();
    xrr_tags_end_session();
    xrr_map_focus_end_session();
    xrr_host_transition_end_session();
    xrr_wounded_end_session();
    xrr_voice_end_session();
}

// After the module resets: several of those read the maps cleared here.
void XrrNetManager::reset_owned_subsystems()
{
    m_players.reset();

    // Not m_peer_db: it lives with the world, and a solo autosave after co-op
    // must still write its sidecar.

    m_dummies.clear();
    // Engine files read the crow set with no role test.
    m_sched_peer_views.clear();
    xrr_crow_set_clear();

    m_link.clear_handoff();
    m_pending_session_reset = false;

    m_ai_broadcast.reset();

    m_rpc.flush();
}

bool XrrNetManager::connect(pcstr input)
{
    // Direct IP only; SteamID joins come through the overlay into join_host.
    if (!strchr(input, '.'))
        return false;

    // CUIMessageBox::GetHost() reformats "IP:PORT" as "IP/port=PORT".
    char buf[64];
    xr_strcpy(buf, sizeof(buf), input);
    if (char* slash = strstr(buf, "/port="))
    {
        *slash = ':';
        memmove(slash + 1, slash + 6, strlen(slash + 6) + 1);
    }
    if (!strchr(buf, ':'))
        xr_strcat(buf, sizeof(buf), ":27015");
    if (join_host_lan(buf))
        return true;
    // In a world, join_host_lan never enters a session; it starts a trial or refuses.
    return m_join_trial.active;
}

bool XrrNetManager::is_connecting() const
{
    return m_awaiting_host && m_link.is_peer_connected() && !g_pGameLevel;
}

void XrrNetManager::on_host_answered()
{
    if (!m_awaiting_host) return;
    m_awaiting_host = false;
    // Tests match this text.
    Msg("[xrRazom] connect answered: the host's first answer reached the menu");
}

void XrrNetManager::cancel_connect()
{
    if (!is_connecting())
    {
        Msg("[xrRazom] cancel_connect ignored: no connect is waiting at the menu");
        return;
    }
    Msg("[xrRazom] cancel_connect: the player cancelled the connect");
    end_session();
}

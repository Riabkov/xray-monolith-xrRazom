#include "stdafx.h"
#include "pch_script.h"
#include "xrr_net_manager.h"
#include "xrr_net_level_change.h"
#include "xrr_send.h"
#include "xrr_host_transition.h"
#include "xrr_world_entry.h"
#include "xrr_rpc_join.h"
#include "xrr_rpc_world.h"
#include "xrr_rpc_monster_ability.h"
#include "xrr_time_authority.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_engine_bridge.h"
#include "../core/xrr_id_space.h"
#include "../core/xrr_lifetime.h"
#include "../player/xrr_player_sync.h"
#include "../player/xrr_peer_proxy.h"
#include "../mirror/xrr_mirror_registry.h"
#include "../sync/xrr_trade_sync.h"
#include "../sync/xrr_npc_lock.h"
#include "../sync/xrr_container_sync.h"
#include "../sync/xrr_destroyable_sync.h"
#include "../sync/xrr_mirror_map.h"
#include "../sync/xrr_artifact_sync.h"
#include "../sync/xrr_item_facts.h"
#include "../sync/xrr_item_se_data.h"
#include "../sync/xrr_world_objects.h"
#include "../sync/xrr_world_seed.h"
#include "../sync/xrr_world_rows.h"
#include "../sync/xrr_world_modes.h"
#include "../sync/xrr_physics_sync.h"
#include "../sync/xrr_heli_sync.h"
#include "../sync/xrr_mounted_gun_sync.h"
#include "../sync/xrr_vehicle_sync.h"
#include "../sync/xrr_alife_teleport.h"
#include "../sync/xrr_tag_sync.h"
#include "../sync/xrr_map_mark_sync.h"
#include "../sync/xrr_possession.h"
#include "ai_space.h"
#include "string_table.h"
#include "../../../xrEngine/x_ray.h"
#include <atomic>
#include "script_engine.h"
#include "game_graph.h"
#include "Level.h"
#include "UIGameCustom.h"
#include "ui/UIDialogWnd.h"
#include "saved_game_wrapper.h"
#include "alife_simulator.h"
#include "alife_time_manager.h"
#include "alife_object_registry.h"
#include "alife_graph_registry.h"
#include "xrServer_Objects_ALife_Monsters.h"
#include <cmath>

static XrrHostTransition s_host_transition;

XrrHostTransition& xrr_host_transition() { return s_host_transition; }
void xrr_host_transition_end_session()   { s_host_transition.reset(); xrr_start_gate_reset(); }

void XrrHostTransition::enter(XrrTransitionPhase next, pcstr why)
{
    using Phase = XrrTransitionPhase;
    static constexpr pcstr names[] = { "Steady", "Transitioning", "SaveLoading" };
    static constexpr struct { Phase from, to; } legal_edges[] = {
        { Phase::Steady,        Phase::Transitioning },
        { Phase::Transitioning, Phase::Transitioning },
        { Phase::Transitioning, Phase::Steady        },
        { Phase::Steady,        Phase::SaveLoading   },
        { Phase::SaveLoading,   Phase::SaveLoading   },
        { Phase::SaveLoading,   Phase::Steady        },
    };
    bool legal = false;
    for (const auto& edge : legal_edges)
        legal |= edge.from == m_phase && edge.to == next;
    xrr_phase_log("transition", names[(u8)m_phase], names[(u8)next], why, legal);
    m_phase = next;
}

void XrrHostTransition::begin()
{
    enter(XrrTransitionPhase::Transitioning, in_flight() ? "host level change during transition"
                                                         : "host level change");
    m_peerdb_keep_live = true;
    xrr_start_gate_arm("host level change");
}

void XrrHostTransition::begin_save_load()
{
    enter(XrrTransitionPhase::SaveLoading, "host save load");
    xrr_start_gate_arm("host save load");
}

bool XrrHostTransition::on_level_live()
{
    if (settled()) return false;
    const bool was_transition = in_flight();
    enter(XrrTransitionPhase::Steady, "level live");
    return was_transition;
}

void XrrHostTransition::abort()
{
    if (in_flight())
        enter(XrrTransitionPhase::Transitioning, "abort during transition");
    m_notice_sent = false;
}

void XrrHostTransition::defer_client_ready(HSteamNetConnection conn, const xr_vector<u8>& raw)
{
    m_deferred_client_ready.push_back(XrrRawMessage{ conn, raw });
}

bool XrrHostTransition::take_deferred_client_ready(xr_vector<XrrRawMessage>& out)
{
    if (m_deferred_client_ready.empty()) return false;
    out.swap(m_deferred_client_ready);
    return true;
}

bool XrrHostTransition::holds_client_ready_from(HSteamNetConnection conn) const
{
    for (const XrrRawMessage& msg : m_deferred_client_ready)
        if (msg.sender == conn && !msg.data.empty() && msg.data[0] == static_cast<u8>(XrrMsgType::CLIENT_READY))
            return true;
    return false;
}

void XrrHostTransition::drop_conn(HSteamNetConnection conn)
{
    m_deferred_client_ready.erase(
        std::remove_if(m_deferred_client_ready.begin(), m_deferred_client_ready.end(),
                       [conn](const XrrRawMessage& msg) { return msg.sender == conn; }),
        m_deferred_client_ready.end());
}

u8 XrrHostTransition::redirects(u64 netid) const
{
    auto it = m_client_ready_redirects.find(netid);
    return it == m_client_ready_redirects.end() ? u8(0) : it->second;
}

void XrrHostTransition::note_redirect(u64 netid)
{
    u8& count = m_client_ready_redirects[netid];
    if (count < 0xFF) ++count;
}

void XrrHostTransition::clear_redirects(u64 netid)
{
    m_client_ready_redirects.erase(netid);
}

void XrrHostTransition::queue_save_load_notify(XrrPendingSaveLoadNotify&& notify)
{
    m_save_load_notify.push_back(std::move(notify));
}

void XrrHostTransition::forget_save_load_notify(u64 netid)
{
    m_save_load_notify.erase(
        std::remove_if(m_save_load_notify.begin(), m_save_load_notify.end(),
                       [netid](const XrrPendingSaveLoadNotify& notify) { return notify.netid == netid; }),
        m_save_load_notify.end());
}

bool XrrHostTransition::take_save_load_notify(xr_vector<XrrPendingSaveLoadNotify>& out)
{
    if (m_save_load_notify.empty()) return false;
    out.swap(m_save_load_notify);
    return true;
}

void XrrHostTransition::reset_for_level()
{
    m_deferred_client_ready.clear();
    m_notice_sent = false;
}

void XrrHostTransition::reset()
{
    if (!settled())
        enter(XrrTransitionPhase::Steady, "session end");
    m_notice_sent      = false;
    m_peerdb_keep_live = false;
    m_deferred_client_ready.clear();
    m_client_ready_redirects.clear();
    m_save_load_notify.clear();
}

// Leaves mirrors, dummy maps and the NPC broadcaster to the caller.
void XrrNetManager::clear_level_sync_state(pcstr level_reason)
{
    m_online_bulk.reset();
    xrr_artifact_end_level();
    xrr_item_facts_end_level(level_reason);
    xrr_physics_end_level();
    xrr_corpse_end_level();
    xrr_mounted_gun_end_level();
    xrr_vehicle_end_level();
    xrr_tags_end_level();
    xrr_map_focus_end_level();
}

// Refused, not queued: a scripted change_level_now refused here is lost.
bool xrr_level_change_refused()
{
    XrrHost* const host = xrr_host();
    xr_string waiting_nick;
    if (!host || !xrr_level_any_peer_in_flight(*host, waiting_nick))
        return false;

    Msg("! [xrRazom] transition blocked — waiting for '%s' to finish loading",
        waiting_nick.c_str());
    host->net.queue_join_notice(waiting_nick.c_str(), "waiting", waiting_nick.c_str());
    // A Lua-accept notice already faded the peers; retract it before the
    // abort clears the latch that records it.
    if (xrr_host_transition().consume_notice_sent())
        xrr_join_notify_transition_cancel(*host);
    xrr_host_transition().abort();
    return true;
}

// True = the caller must abort the local transition.
bool xrr_intercept_level_change(u16 gvid, u32 lvid,
                                const Fvector& pos, const Fvector& angles)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr) return false;

    XrrPeer* const peer = xrr_peer();
    if (peer && !mgr->host_directed_level_change())
    {
        // Behind the load screen a changer contact is the blind actor standing in
        // one. Dropped, not deferred: a queued request would fire a stale group transition.
        if (xrr_world_entry().behind_load_screen())
        {
            Msg("! [xrRazom] PEER_LEVEL_REQUEST suppressed — load-screen hold active");
            return true;
        }
        xrr_level_send_peer_request(*peer, gvid, lvid, pos, angles);
        return true;
    }
    mgr->set_host_directed_level_change(false);

    // A remote-initiated transition can land with a dialog open, and teardown
    // skips StopMenu, leaking the cursor's shown state into the next level.
    if (mgr->is_session_active() && CurrentGameUI())
    {
        for (int i = 0; i < 8; ++i)
        {
            CUIDialogWnd* top = CurrentGameUI()->TopInputReceiver();
            if (!top) break;
            top->HideDialog();
            if (CurrentGameUI()->TopInputReceiver() == top)
                break;  // dialog refused to hide — don't spin
        }
    }

    mgr->on_host_level_change(gvid, lvid, pos, angles);
    return false;
}

// Seeded before setup_current_level() reads the vertex: its load is bReady-latched,
// so a relocation after it would leave the peer on fake_start. update()'s own add()
// then registers the actor onto the seeded vertex.
bool xrr_relocate_join_actor(CSE_ALifeCreatureActor* actor)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->pending_join().has()) return false;
    if (!actor) return false;

    const XrrPendingJoin& pj = mgr->pending_join();
    actor->m_tGraphID = static_cast<GameGraph::_GRAPH_ID>(pj.gvid());
    actor->m_tNodeID  = pj.lvid();
    actor->o_Position.set(pj.x(), pj.y(), pj.z());
    // As CALifeUpdateManager::change_level stamps a changer's angles.
    actor->o_Angle.set(0.f, pj.yaw(), 0.f);
    actor->o_torso.yaw   = pj.yaw();
    actor->o_torso.pitch = 0.f;
    actor->o_torso.roll  = 0.f;

    Msg("[xrRazom] Actor start level seeded to join target: gvid=%u lvid=%u pos=(%.1f,%.1f,%.1f) yaw=%.2f",
        pj.gvid(), pj.lvid(), pj.x(), pj.y(), pj.z(), pj.yaw());

    xrr_world_entry().arm_join_relocated();
    mgr->pending_join().clear();

    // A graph-vertex boot never reaches change_level's reset of this flag.
    mgr->set_host_directed_level_change(false);
    return true;
}

// Split from xrr_relocate_join_actor: health rides WORLD_CREATE, which lands only in
// the boot hold after the connect. Seeded on the CSE because net_Spawn's reinit()
// runs before SetfHealth.
static void xrr_seed_join_health()
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || mgr->is_host() || !ai().get_alife()) return;
    // Any other load (a plain transition, a solo save load) owns its actor's health.
    if (!xrr_world_entry().take_join_relocated()) return;

    CSE_ALifeDynamicObject* obj = ai().alife().objects().object(0, true);
    if (!obj) return;
    CSE_ALifeCreatureActor* actor = smart_cast<CSE_ALifeCreatureActor*>(obj);
    if (!actor) return;

    // Floored alive: a <=0 spawn stamps m_level_death_time and breaks
    // AlreadyDie/KillEntity; a join into death is killed once the world is live.
    const float join_hp = xrr_world_entry().join_health();
    xrr_world_entry().set_join_died(join_hp <= 0.f);
    actor->set_health(_max(join_hp, 0.01f));

    Msg("[xrRazom] Actor join health seeded: hp=%.3f%s", actor->get_health(),
        xrr_world_entry().join_died() ? " (joined dead — kill deferred to world-live)" : "");
}

static pcstr boot_abort_reason(XrrNetManager* mgr)
{
    if (!mgr->is_connected_to_host())
        return "host connection lost";
    if (mgr->session_reset_pending())
        return "session reset received";
    if (xrr_world_entry().await_bundle_expired())
    {
        // The one abort nothing else reports, so it ends the session itself.
        mgr->set_pending_error("ui_xrr_gear_bundle_timeout");
        mgr->request_session_reset();
        return "gear bundle not received in time";
    }
    return nullptr;
}

static XrrBootHold boot_abort(pcstr step, pcstr reason)
{
    Msg("![xrRazom] %s: %s — load aborted, returning to the main menu", step, reason);
    xrr_world_entry().clear_await_bundle();
    xrr_world_entry().clear_await_group();
    return XRR_BOOT_ABORT;
}

// A building boot overtaken by a newer LOAD_LEVEL holds the wrong cut: it aborts,
// and the menu's join pump starts the newer one.
static XrrBootHold boot_abort_superseded(XrrNetManager* mgr, pcstr reason)
{
    // Only the newest held LOAD_LEVEL and what followed it, as replay_deferred_load_level picks.
    xr_vector<XrrRawMessage> held;
    xrr_world_entry().take_deferred_load_level(held);
    xr_vector<XrrRawMessage> front;
    for (size_t i = held.size(); i-- > 0; )
    {
        if (held[i].data.empty() || static_cast<XrrMsgType>(held[i].data[0]) != XrrMsgType::LOAD_LEVEL)
            continue;
        front.assign(std::make_move_iterator(held.begin() + i), std::make_move_iterator(held.end()));
        break;
    }
    mgr->requeue_superseded_boot(front);

    // A boot already resetting holds no load screen to keep.
    xrr_world_entry().enter(xrr_world_entry().behind_load_screen() ? XrrEntryPhase::Superseded
                                                                   : XrrEntryPhase::Idle,
                            "boot superseded");
    xrr_world_entry().drop_held_actor_state("boot superseded");
    xrr::worldrows::peer_reset("boot superseded");
    xrr::worldseed::peer_drop_pending();
    return boot_abort("await cut", reason);
}

// A building boot cannot proceed without the host's world. Ends the session with
// a reason, as the bundle timeout does.
static XrrBootHold boot_abort_no_cut(XrrNetManager* mgr)
{
    mgr->set_pending_error("ui_xrr_session_lost_during_load");
    mgr->request_session_reset();
    return boot_abort("await cut", "the host's world cut is incomplete");
}

// Before the server exists, so the build can register the host's rows. Pure C++
// on a peer: the pull dispatches only the world cut, and the game VM is not up yet.
XrrBootHold xrr_await_world_cut()
{
    XrrNetManager* mgr = XrrNetManager::get();
    // Tested before the pull: on the host a pull handles HELLO inline, into Lua.
    if (!mgr || mgr->is_host()) return XRR_BOOT_PROCEED;

    // Every peer boot is a LOAD_LEVEL's; any other start is a solo world, which would
    // otherwise boot as a peer's (a console start, or a join still connecting).
    if (mgr->is_session_active() && !xrr_world_entry().booting())
    {
        Msg("![xrRazom] a world is starting with no LOAD_LEVEL behind it — the peer session ends");
        mgr->end_session();
        return XRR_BOOT_PROCEED;
    }

    // WORLD_CREATE dispatched at the menu: its cut came ahead of it on the same stream.
    if (!xrr_world_entry().awaiting_world_create())
        return xrr::worldrows::peer_rows_missing() ? boot_abort_no_cut(mgr) : XRR_BOOT_PROCEED;

    // A ChangeLevel reload builds nothing: the newer LOAD_LEVEL replays from its world.
    const bool builds = xrr::worldrows::peer_rows_expected();

    // A WORLD_CREATE behind a deferred LOAD_LEVEL is parked there, out of the scan's reach.
    if (xrr_world_entry().has_deferred_load_level())
        return builds ? boot_abort_superseded(mgr, "a newer LOAD_LEVEL is deferred") : XRR_BOOT_PROCEED;

    XrrMsgType type = XrrMsgType::HELLO;
    xr_vector<u8> payload;
    if (mgr->poll_boot_message(type, payload))
    {
        if (type == XrrMsgType::WORLD_CREATE)
        {
            // Left queued: the hold dispatches it in order. The build needs the
            // lease and the clock before then; the handler re-stamps the clock.
            XrrReader rd(payload.data(), payload.size());
            xr_vector<u16> lease;
            u64   host_ms = 0;
            float tf      = 1.f;
            if (!xrr_read_world_create_head(rd, lease, host_ms, tf))
            {
                Msg("![xrRazom] await cut: queued WORLD_CREATE head malformed");
                return boot_abort_no_cut(mgr);
            }
            xrr::idspace::peer_stash_queued_lease(lease.data(), (u32)lease.size());
            if (host_ms)
                xrr_world_entry().set_pending_clock(host_ms, tf, Device.TimerAsync());
            return xrr::worldrows::peer_rows_missing() ? boot_abort_no_cut(mgr) : XRR_BOOT_PROCEED;
        }
        if (type == XrrMsgType::LOAD_LEVEL)
            return builds ? boot_abort_superseded(mgr, "a newer LOAD_LEVEL is queued ahead of WORLD_CREATE")
                          : XRR_BOOT_PROCEED;
        // Left queued for the menu's join-flow dispatch, which reports its reason.
        return boot_abort("await cut", "SESSION_RESET queued");
    }

    if (pcstr reason = boot_abort_reason(mgr))
        return boot_abort("await cut", reason);
    Sleep(10);
    return XRR_BOOT_WAIT;
}

// The loading pump never ticks update(), so the hold pulls the wire itself.
XrrBootHold xrr_boot_hold()
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || mgr->is_host() || !xrr_world_entry().awaiting_bundle()) return XRR_BOOT_PROCEED;

    if (lua_State* L = mgr->lua_state())
        mgr->pump_join_flow(L);

    if (!xrr_world_entry().awaiting_bundle())
    {
        Msg("[xrRazom] boot hold: world-create data and actor snapshot landed — load proceeds");
        return XRR_BOOT_PROCEED;
    }

    if (pcstr reason = boot_abort_reason(mgr))
        return boot_abort("boot hold", reason);
    Sleep(10);
    return XRR_BOOT_WAIT;
}

static void xrr_apply_world_create()
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || mgr->is_host()) return;

    // The host's clock first: every seam below reads it. No credit for the load:
    // the frozen dwTimeGlobal catches up in one step after the pump, charging it anyway.
    {
        u64 host_ms = 0; float tf = 1.f; u32 recv_ms = 0;
        if (xrr_world_entry().take_pending_clock(host_ms, tf, recv_ms) && ai().get_alife())
        {
            // Otherwise the world runs at alife.ltx's factor until Phase B.
            xrr_apply_time_factor(tf);
            const s64 stamp_to_boot_ms = s64(Device.dwTimeGlobal) - s64(recv_ms);
            const s64 host_at_boot     = s64(host_ms) + s64(double(tf) * double(stamp_to_boot_ms));
            const s64 local            = s64(ai().alife().time_manager().game_time());
            const s64 delta            = host_at_boot - local;
            if (delta > 0)
                xrr_apply_clock_delta_ms(u64(delta));
            Msg("[xrRazom][time] world-create clock: %+.3f game-sec (stamp %+.1f s from the boot's frame, tf=%.1f)%s",
                double(delta) / 1000.0, double(-stamp_to_boot_ms) / 1000.0, tf,
                delta > 0 ? "" : " — already ahead, kept");
        }
    }

    // A no-op after a peer build, which prepared before its first mint; a
    // ChangeLevel reload builds nothing, so it prepares here.
    xrr::idspace::peer_prepare_world_ids("peer bootstrap (pre-gear)");
    xrr::idspace::peer_reset_world_ids_latch();

    // Before the actor binder's on_game_load, where several mode readers decide.
    u8 world_modes = 0;
    if (xrr_world_entry().take_pending_world_modes(world_modes))
        xrr_world_modes_apply(ai().script_engine().lua(), world_modes);

    if (!mgr->pending_restore().has_pending()) return;
    mgr->pending_restore().inject_at_world_create();
}

void xrr_apply_join_world()
{
    xrr_seed_join_health();
    xrr_apply_world_create();
}

void XrrNetManager::end_level(pcstr level_reason)
{
    // The peer-world flag holds until end_objects(): cleared early, it
    // would un-gate live mirrors that nothing drives.
    m_mirrors.begin_level_teardown();
    m_dummies.drop_deferred_equipped();
    clear_level_sync_state(level_reason);
    m_pending_restore.clear();

    // Also clears the notice latch: a peer sets it and never consumes it.
    xrr_host_transition().reset_for_level();
    xrr_lifetime_end(XrrLifetime::Level);
}

// No role test: each step clears host or peer state that is empty on the other role.
void XrrNetManager::end_world(pcstr level_reason, pcstr world_reason)
{
    end_level(level_reason);
    xrr_world_seed_end_world();
    xrr::worldrows::peer_reset(world_reason);
    xrr_lifetime_end(XrrLifetime::World);
}

// Runs once every live CObject is destroyed, on net_Stop and on a same-level
// QuickLoad (which never reaches net_Stop); idempotent across both.
void XrrNetManager::end_objects()
{
    // An unanswered join trial belongs to the world going away: a later acceptance would end
    // whatever stands then (a loaded save, the next level, a new game). An accepted trial is
    // the one leaving; its own disconnect lands here.
    if (!m_join_trial.accepted)
        cancel_join_trial("the world it was asked from is unloading");
    drop_join_question();

    const size_t dummies = m_dummies.ids().size();
    m_mirrors.clear();
    m_dummies.clear();
    xrr_peer_world_end();
    leave_live_world("level objects removed");
    // Forced: a save load's proxies re-register at the old count, so update()'s
    // compare would leave the rebuilt VM on xrr_core's seed.
    sync_lua_session_flags(true);
    xrr_possession_end_objects();
    xrr_monster_ability_end_objects();
    if (dummies)
        Msg("[xrRazom] level objects removed — dropped %u dummy registrations", (u32)dummies);
    xrr_lifetime_end(XrrLifetime::Objects);
}

// Runs before the engine unloads the current level.
void XrrNetManager::on_host_level_change(u16 target_gvid, u32 target_lvid,
                                         const Fvector& target_pos,
                                         const Fvector& target_angles)
{
    // Consumed even without peers: a stale latch would mute the next transition's notice.
    XrrHostTransition& tr = xrr_host_transition();
    const bool notice_already_sent = tr.consume_notice_sent();

    if (!m_is_host)
    {
        tr.abort();
        return;
    }

    // Peers or none: what the host keeps of the level being left would meet the next joiner.
    auto leave_level = [this] {
        end_level("level transition");
        leave_live_world("host level change");
    };

    if (m_players.peers().empty())
    {
        tr.abort();
        leave_level();
        return;
    }

    const CGameGraph::CVertex* gv = ai().game_graph().vertex(target_gvid);
    LPCSTR level_name = *ai().game_graph().header().level(gv->level_id()).name();

    Msg("[xrRazom] Host level change -> %s.  Broadcasting LOAD_LEVEL to %u peers.",
        level_name, (u32)m_players.peers().size());

    // Every host transition reaches here: announce it unless its accept already did.
    if (!notice_already_sent)
    {
        Msg("[xrRazom] transition pending (seam C: host-initiated, no Lua wrap) "
            "-> notifying %u peers", (u32)m_players.peers().size());
        xrr_join_notify_transition_pending();
        // Our own send re-latched it.
        tr.consume_notice_sent();
    }

    // A same-level ChangeLevel respawns the actor empty; a cross-level one reloads
    // the peer's autosave with its inventory, so a bundle there would duplicate it.
    const bool same_level =
        g_pGameLevel && (0 == xr_strcmp(level_name, Level().name().c_str()));

    // The reciprocal changer sits behind target_angles; fanning peers forward
    // keeps them from bouncing the group back mid-load.
    Fvector fwd;   fwd.setHP(target_angles.y, 0.f);
    const Fvector right{ fwd.z, 0.f, -fwd.x };
    const float kForward = 0.6f;   // push past the doorway, clear of the changer
    const float kLateral = 0.7f;   // abreast spacing (~capsule width, no overlap)
    // Cars take the side slots, a car's width apart on alternating sides; walkers keep the
    // middle, where the host itself lands. The y is the changer's, unsnapped that far out.
    const float kCarLateral = 4.5f;
    const int   peer_n   = static_cast<int>(m_players.peers().size());
    auto landing = [&](float lateral) {
        const float ox = fwd.x * kForward + right.x * lateral;
        const float oz = fwd.z * kForward + right.z * lateral;
        return Fvector{ target_pos.x + ox, target_pos.y, target_pos.z + oz };
    };
    auto car_landing = [&](int slot) {
        return landing(float(slot / 2 + 1) * kCarLateral * ((slot & 1) ? -1.f : 1.f));
    };

    // All before the first LOAD_LEVEL: behind one, a move lands in the world that peer
    // has already saved. One slot per car however many sit in it; each occupant lands at it.
    xr_vector<std::pair<u16, Fvector>> carried;
    auto carry = [&](u64 netid, Fvector& at) {
        const u16 car_id = xrr_vehicle_held_by(this, netid);
        if (car_id == u16(-1)) return false;
        for (const auto& car : carried)
        {
            if (car.first != car_id) continue;
            at = car.second;
            return true;
        }
        at = car_landing(int(carried.size()));
        xrr_alife_teleport_host(car_id, target_gvid, target_lvid, at);
        carried.emplace_back(car_id, at);
        return true;
    };
    Fvector car_pos;
    // The host lands at the exit and is reseated in its car wherever that is.
    if (carry(get_my_snetid(), car_pos))
        xrr_alife_teleport_keep_holder();
    xr_vector<Fvector> landings;
    landings.reserve(peer_n);
    for (const auto& peer : m_players.peers())
    {
        if (carry(peer.netid, car_pos))
            landings.push_back(car_pos);
        else
            landings.push_back(landing((int(landings.size()) - (peer_n - 1) * 0.5f) * kLateral));
    }

    int peer_idx = 0;
    const XrrWorldRowsBatch rows_batch;
    for (const auto& peer : m_players.peers())
    {
        xr_string nick = m_players.peer_nickname(peer.netid);
        PeerPlayerData* pd = m_peer_db.find(nick.c_str());
        // Still at faction select, it has no world to move: a LOAD_LEVEL would boot it
        // without a cut. Character select sends it the full join.
        if (!pd || !pd->has_character)
        {
            Msg("[xrRazom] host transition: '%s' has no character yet — no LOAD_LEVEL", nick.c_str());
            ++peer_idx;
            continue;
        }
        pcstr faction = !pd->faction.empty() ? pd->faction.c_str() : "";

        const Fvector& peer_pos = landings[peer_idx];

        pd->last_level = level_name;
        // change_level()'s autosave runs before the peer reports from the new
        // level; a stale last_pos there reloads the peer under the map.
        pd->last_pos   = peer_pos;
        pd->bolts_await_report = !same_level;

        // Health rides even without a bundle, or the peer heals to full.
        xrr_level_send_load_level(m_host_ctx, peer.netid, level_name, target_lvid, target_gvid,
                                  peer_pos.x, peer_pos.y, peer_pos.z, target_angles.y,
                                  faction, /*with_cut=*/same_level,
                                  same_level ? pd : nullptr, XRR_LOAD_TRANSITION,
                                  pd->health);
        ++peer_idx;
    }

    leave_level();

    for (const auto& peer : m_players.peers())
        m_players.clear_ready(peer.netid, "transition");

    // Lets the next world going live tell this transition from an initial join.
    tr.begin();

    Msg("[xrRazom] Host level change: broadcast done, state reset for %s.", level_name);
}

static bool xrr_block_host_save_load()
{
    XrrHost* const host = xrr_host();
    if (!host)
        return false;

    xr_string waiting_nick;
    if (!xrr_level_any_peer_in_flight(*host, waiting_nick))
        return false;

    Msg("! [xrRazom] save load blocked — waiting for '%s' to finish loading",
        waiting_nick.c_str());
    host->net.queue_join_notice(waiting_nick.c_str(), "waiting", waiting_nick.c_str());
    return true;
}

// Unregistered here, not at its link's close: that lands after the load, against the
// loaded world.
static void send_away_without_data(XrrHost& host, u64 netid)
{
    XrrWriter writer;
    writer.w_u8(1);  // reason: no peer data in loaded save
    xrr_send_to(host, netid, XrrMsgType::SESSION_RESET, writer.buf);
    XrrPlayerManager* const players = host.net.get_player_manager();
    players->note_sent_away(players->conn_by_netid(netid));
    host.net.unregister_peer(netid, host.net.lua_state(), "session reset");
}

// Peers or none: the next joiner meets the loaded world only.
static void reset_for_save_load(XrrNetManager& net)
{
    // Spots, queued creation rows, squad rows and the se_object send state outlive a transition but
    // not a save load: they are keyed on the discarded world's ids and timeline.
    net.end_world("level transition", "save load");
    net.ai_broadcast().reset();
    net.phys_broadcast().reset();
    net.corpse_broadcast().reset();
    xrr_player_sync_reset();
    // Every lease is superseded: a DETACH peer's pool dies with its world and its WORLD_CREATE
    // mints a fresh one. A faction-screen peer has none: handle_peer_character_select holds
    // its choice until the loaded world is live. Freed while this generator lives.
    xrr::idspace::host_free_all_leases();
}

void xrr_level_on_host_save_load(pcstr save_name)
{
    XrrHost* const host = xrr_host();
    if (!host)
        return;

    // The load's g_tutorial->Stop() runs the game_over screen's `main_menu on`; a menu
    // opened now loses its dialog to the ALife rebuild but stays flagged active.
    xrr_arm_host_menu_block();

    if (!save_name || !save_name[0])
        return;

    // Consumed only to disarm: a save load always rereads PeerDb from the sidecar.
    xrr_host_transition().consume_peerdb_keep_live();

    // Before any early return: an unflushed previous save-load must not replay here.
    xrr_host_transition().clear_save_load_notify();

    if (host->net.get_player_manager()->peers().empty())
    {
        reset_for_save_load(host->net);
        // Even without peers, PeerDb must follow the save or the next joiner
        // is mis-routed to the faction screen.
        xrr_level_on_alife_load(&host->net, save_name, /*loaded_from_save=*/true);
        Msg("[xrRazom] on_host_save_load: no peers — PeerDb refreshed from '%s' (%s)",
            save_name, host->net.peer_db().empty() ? "no sidecar/empty" : "entries loaded");
        return;
    }

    XrrPeerDb save_db;
    save_db.load(save_name);

    if (!CSavedGameWrapper::saved_game_exist(save_name))
    {
        Msg("[xrRazom] on_host_save_load: save '%s' not found — skipping peer notify", save_name);
        return;
    }

    CSavedGameWrapper wrapper(save_name);

    // The engine loads the level of the actor's vertex. The header's level comes from the
    // loaded level graph, which in change_level's autosave is still the level being left.
    // Anchored on the actor's saved location: an arbitrary vertex can lie outside the playable area.
    GameGraph::_GRAPH_ID best_gvid   = wrapper.actor_graph_id();
    u32                  best_lvid   = wrapper.actor_node_id();
    Fvector              fallback_pos = wrapper.actor_position();
    LPCSTR level_name;
    if (best_gvid < ai().game_graph().header().vertex_count())
    {
        const GameGraph::_LEVEL_ID level_id = ai().game_graph().vertex(best_gvid)->level_id();
        level_name = *ai().game_graph().header().level(level_id).name();
    }
    else
    {
        // No usable actor vertex: the header's level, at its first vertex.
        level_name = wrapper.level_name();
        const CGameGraph::SLevel& lvl = ai().game_graph().header().level(level_name);
        best_gvid = GameGraph::_GRAPH_ID(-1);
        GameGraph::_GRAPH_ID vertex_count = ai().game_graph().header().vertex_count();
        for (GameGraph::_GRAPH_ID i = 0; i < vertex_count; ++i)
        {
            if (ai().game_graph().vertex(i)->level_id() == lvl.id())
            {
                best_gvid   = i;
                fallback_pos = ai().game_graph().vertex(i)->level_point();
                break;
            }
        }
        if (best_gvid == GameGraph::_GRAPH_ID(-1))
        {
            Msg("! [xrRazom] on_host_save_load: no game vertex found for level '%s'", level_name);
            return;
        }
        best_lvid = ai().game_graph().vertex(best_gvid)->level_vertex_id();
    }

    Msg("[xrRazom] on_host_save_load: save='%s' level='%s' gvid=%u lvid=%u  peers=%u  sidecar_entries=%s",
        save_name, level_name, (u32)best_gvid, best_lvid,
        (u32)host->net.get_player_manager()->peers().size(), save_db.empty() ? "empty" : "present");

    XrrPlayerManager* const players = host->net.get_player_manager();
    xr_vector<u64> sent_away;
    for (const auto& peer : players->peers())
    {
        const xr_string& nick = players->peer_nickname(peer.netid);
        if (save_db.find(nick.c_str()))
            continue;
        // A peer still on the faction screen is kept: its character select
        // is built live against the loaded world.
        const PeerPlayerData* cur = host->net.peer_db().find(nick.c_str());
        if (cur && !cur->has_character)
        {
            Msg("[xrRazom] on_host_save_load: keeping pending peer '%s' (netid=%llu) — no character yet",
                nick.c_str(), peer.netid);
            continue;
        }
        sent_away.push_back(peer.netid);
    }

    // Ahead of the DETACHes, so the other peers see it leave this world.
    for (u64 netid : sent_away)
    {
        Msg("[xrRazom] on_host_save_load: SESSION_RESET (no data) sent to '%s' (netid=%llu)",
            players->peer_nickname(netid).c_str(), netid);
        send_away_without_data(*host, netid);
    }

    int peer_idx = 0;

    for (const auto& peer : players->peers())
    {
        xr_string nick = players->peer_nickname(peer.netid);
        PeerPlayerData* pd = save_db.find(nick.c_str());

        if (pd)
        {
            pcstr faction = pd->faction.empty() ? "" : pd->faction.c_str();

            // Sidecar entries carry over across re-saves for an absent peer, so
            // last_pos can belong to another level.
            const bool saved_pos_valid = pd->last_level == level_name
                                      && pd->last_pos.magnitude() > 0.1f;
            Fvector spawn_pos = saved_pos_valid ? pd->last_pos : fallback_pos;
            if (!saved_pos_valid)
                Msg("[xrRazom] on_host_save_load: '%s' saved pos unusable (last_level='%s', loading '%s') — spawning at host save position",
                    nick.c_str(), pd->last_level.c_str(), level_name);

            // Kept tight so a peer near a changer isn't pushed into it.
            const float angle = peer_idx * 2.09f;
            spawn_pos.x += std::cos(angle) * 0.5f;
            spawn_pos.z += std::sin(angle) * 0.5f;

            // No bundle yet: ids minted now would collide with ones the save reclaims.
            xrr_level_send_load_level(*host, peer.netid, level_name, best_lvid, best_gvid,
                                      spawn_pos.x, spawn_pos.y, spawn_pos.z, /*yaw=*/0.f,
                                      faction, /*with_cut=*/false,
                                      /*pd=*/nullptr, XRR_LOAD_SAVE_LOAD_DETACH,
                                      pd->health);
            // Its flush at this LOAD_LEVEL, and any report in flight, would land
            // on the record the load is about to reread.
            players->begin_report_discard(peer.netid);

            XrrPendingSaveLoadNotify notify;
            notify.netid      = peer.netid;
            notify.nick       = nick;
            notify.level_name = level_name;
            notify.faction    = faction;
            notify.lvid       = best_lvid;
            notify.gvid       = best_gvid;
            notify.pos        = spawn_pos;
            xrr_host_transition().queue_save_load_notify(std::move(notify));
            ++peer_idx;

            Msg("[xrRazom] on_host_save_load: detach LOAD_LEVEL sent to '%s' (netid=%llu) — "
                "%u-item bundle deferred to the alife-load seam, reports discarded until its CLIENT_READY",
                nick.c_str(), peer.netid, (u32)pd->inventory.size());
        }
    }

    reset_for_save_load(host->net);

    // Each peer gets a fresh cut once the save is loaded; nothing until then.
    for (const auto& peer : players->peers())
    {
        players->clear_ready(peer.netid, "save load");
        players->clear_world(peer.netid);
    }

    // Rerun once the load has restored its ids; idempotent.
    xrr_level_on_alife_load(&host->net, save_name, /*loaded_from_save=*/true);

    Msg("[xrRazom] on_host_save_load: state reset complete for save '%s'.", save_name);
}

// The .xrr_peers sidecar is the single source of truth, written only at save creation.
void xrr_level_on_alife_load(XrrNetManager* mgr, pcstr game_name, bool loaded_from_save)
{
    const bool keep_live = xrr_host_transition().consume_peerdb_keep_live();

    if (keep_live)
    {
        // The live PeerDb is a superset: the sidecar plus what departing peers
        // reported since. Reloading would drop their m_data and pstor flushes.
        Msg("[xrRazom][PeerDb] level transition — keeping live entries "
            "(sidecar reload skipped)");
    }
    else
    {
        mgr->peer_db().clear();
        if (loaded_from_save && game_name && game_name[0])
            mgr->peer_db().load(game_name);
        // A peer resumes the seat its own transition save noted; it has no sidecar.
        // A menu load runs before hosting starts.
        if (mgr->is_host() || mgr->will_host())
            xrr_vehicle_resume_saved_seat(mgr->peer_db().loaded_host_car(), mgr->peer_db().loaded_host_seat());
    }

    for (const auto& peer : mgr->get_player_manager()->peers())
    {
        xr_string nick = mgr->get_player_manager()->peer_nickname(peer.netid);
        if (PeerPlayerData* pd = mgr->peer_db().find(nick.c_str()))
        {
            pd->netid     = peer.netid;
            pd->connected = true;
        }
    }
}

void xrr_level_flush_save_load_notify(XrrHost& host)
{
    // A link that closed during the load is otherwise drained only by a later frame, after
    // its bundle was served. The unregister forgets its notify.
    host.net.drain_pending_disconnects(host.net.lua_state());

    xr_vector<XrrPendingSaveLoadNotify> pending;
    if (!xrr_host_transition().take_save_load_notify(pending)) return;

    const XrrWorldRowsBatch rows_batch;
    for (const XrrPendingSaveLoadNotify& notify : pending)
    {
        PeerPlayerData* pd = host.net.peer_db().find(notify.nick.c_str());
        if (!pd)
        {
            // The peer holds its boot for a bundle; the reset lets it abort now
            // rather than at the hold's ceiling.
            Msg("! [xrRazom] save-load notify: no PeerDb entry for '%s' after the load — "
                "SESSION_RESET (no data) sent instead of LOAD_LEVEL", notify.nick.c_str());
            send_away_without_data(host, notify.netid);
            continue;
        }

        // No LOAD_LEVEL: one landing mid-boot is deferred, and would take this
        // WORLD_CREATE, the message the boot hold waits for, down with it.
        if (!xrr_level_send_world_create(host, notify.netid, notify.level_name.c_str(),
                                         notify.faction.c_str(), /*with_cut=*/true, pd, pd->health))
            continue;

        Msg("[xrRazom] save-load notify: WORLD_CREATE sent to '%s' (netid=%llu) with %u inv items "
            "— minted against the LOADED world", notify.nick.c_str(), notify.netid,
            (u32)pd->inventory.size());
    }
}

void xrr_on_alife_save(const char* save_name)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr) return;
    // Otherwise PeerDb saves the relations snapshot from the last disconnect.
    xrr_proxy_snapshot_all_relations();
    const u64 now = xrr_game_time_now_ms();
    for (auto& kv : mgr->peer_db())
        if (kv.second.connected)
            kv.second.last_seen = now;
    // Noted on a peer too: its transition reloads its own save, which has no sidecar.
    u16 car_id;
    u8  seat;
    xrr_vehicle_note_saved_seat(car_id, seat);
    mgr->peer_db().save(save_name, car_id, xrr_host() ? seat : u8(0));
}

// Every reservation the replaced generator held is re-taken here: a fresh mint
// from on_register() onwards takes the lowest free id, leased or not.
void xrr_on_alife_ids_restored(const char* save_name, bool loaded_from_save)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr) return;

    xrr_level_on_alife_load(mgr, save_name, loaded_from_save);

    // The marks belong to the replaced generator, and a keep-live transition
    // carries PeerDb across it.
    xrr_forget_gear_reservations();

    R_ASSERT2(!g_pGameLevel || !Level().Server || Level().Server == &ai().alife().server(),
              "xrRazom: the alife restored its ids into another server's generator");

    // Gated on world history: the load that starts a hosting session runs
    // before the session does.
    if (!xrr_is_peer_session() && mgr->peer_db().has_any_character())
        xrr_reserve_gear_ids_after_load();

    // After the gear: losing a lease id is cheap, losing a gear id re-keys an item.
    if (xrr_host())
    {
        xrr::idspace::host_reserve_wire_sentinels("after load");
        xrr::idspace::host_reserve_lease_records_after_load();
    }
}

void xrr_on_alife_load(const char* game_name, bool loaded_from_save)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr) return;

    // Before any host creature can arrive.
    if (xrr_is_peer_session())
        xrr_peer_world_begin();

    if (xrr_host())
    {
        // A bare reservation of the replaced generator; the next join mints a fresh one.
        xrr_proxy_drop_host_actor_wire_id("alife load");
        xrr::idspace::host_audit_lease_records("alife load");
    }

    // Only now: the bundle is served from this world's generator and sidecar.
    if (XrrHost* host = xrr_host())
        xrr_level_flush_save_load_notify(*host);
}

static bool start_gate_holds_load();

// Host: the start gate holds it. Peer: the hold lasts until the world is in, then on in
// AwaitStart until the host's WORLD_START, which releases it.
bool xrr_should_hold_load()
{
    if (xrr_host())
        return start_gate_holds_load();
    XrrNetManager* mgr = XrrNetManager::get();
    XrrWorldEntry& entry = xrr_world_entry();
    if (!mgr || !entry.behind_load_screen())
        return false;
    if (!entry.awaiting_start() && mgr->world_sync_ready())
    {
        entry.enter(XrrEntryPhase::AwaitStart, "world ready");
        xrr_level_set_load_status(CStringTable().translate("ui_xrr_await_world_start").c_str());
    }
    return true;
}

static void xrr_on_host_save_load(const char* save_name)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (mgr) xrr_level_on_host_save_load(save_name);
}

bool xrr_host_save_load_refused(const char* save_name)
{
    if (xrr_block_host_save_load())
        return true;
    if (save_name && xr_strlen(save_name))
    {
        xrr_on_host_save_load(save_name);
        // Past this gate the engine always tears the world down: the load commands vet the
        // save before M_LOAD_GAME is sent, and ClientReceive then QuickLoads or reconnects.
        // The loaded world's first update ends the phase.
        if (xrr_host())
            xrr_host_transition().begin_save_load();
    }
    return false;
}

void xrr_broadcast_game_saved(const char* save_name)
{
    if (XrrHost* host = xrr_host())
        host->net.broadcast_game_saved(save_name);
}

void xrr_send_peer_load_last_save_request()
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (mgr) mgr->send_peer_load_last_save_request();
}

void xrr_send_peer_quicksave_request()
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (mgr) mgr->send_peer_quicksave_request();
}

// Live, not ready: ready flips before the peer applies its gear restore, and a
// transition in that gap autosaves an actor with no money and nothing equipped.
bool xrr_level_any_peer_in_flight(XrrHost& host, xr_string& out_nick)
{
    for (const XrrPlayerManager::PeerInfo& info : host.net.get_player_manager()->peers())
    {
        const PeerPlayerData* pd = host.net.peer_db().find(info.nickname.c_str());
        if (!pd || !pd->has_character) continue;
        if (host.net.get_player_manager()->is_live(info.netid)) continue;
        out_nick = info.nickname;
        return true;
    }
    return false;
}

// The world-start gate (host). A host move that rebuilds the world arms it; the new world goes
// live paused behind the host's load screen until every peer with a character is in (or the
// ceiling passes), then shows the host's prompt still paused. The prompt's dismissal unpauses
// and sends WORLD_START to every live peer, so all worlds start together; a peer that goes live
// later is started at once from handle_peer_live. The world-live edge runs on the scheduler
// pass's thread, so it only flags; the main-thread tick pauses.
enum class XrrStartGate : u8 { Off, Armed, NewWorld, Holding, Prompt };
static std::atomic<XrrStartGate> s_start_gate{ XrrStartGate::Off };
static u32       s_start_gate_since = 0;
static xr_string s_start_gate_waiting;

// A peer still loading after this keeps no one waiting: the host's prompt shows, and the peer
// starts on its own PEER_LIVE.
static constexpr u32 XRR_START_GATE_CEILING_MS = 120000;

extern bool g_bDisableAllInput;   // the flag behind level.disable_input()

void xrr_level_set_load_status(pcstr text)
{
    xr_strcpy(pApp->ls_tip_number, text ? text : "");
}

static void start_gate_show_waiting(const xr_string& nick)
{
    if (nick == s_start_gate_waiting) return;
    s_start_gate_waiting = nick;
    string512 line;
    xr_sprintf(line, CStringTable().translate("ui_xrr_waiting_for_player").c_str(), nick.c_str());
    xrr_level_set_load_status(line);
    Msg("[xrRazom] start gate: waiting for %s", nick.c_str());
}

static void start_gate_to_prompt(pcstr why)
{
    s_start_gate = XrrStartGate::Prompt;
    g_bDisableAllInput = false;
    s_start_gate_waiting.clear();
    xrr_level_set_load_status(nullptr);
    Msg("[xrRazom] start gate: prompt (%s) after %u ms", why, Device.dwTimeContinual - s_start_gate_since);
}

static bool start_gate_holds_load()
{
    const XrrStartGate gate = s_start_gate;
    return gate == XrrStartGate::Armed || gate == XrrStartGate::NewWorld || gate == XrrStartGate::Holding;
}

void xrr_start_gate_arm(pcstr why)
{
    // Off: each peer is sent WORLD_START as soon as its PEER_LIVE lands.
    if (!g_xrr_flags.test(XRR_SET_WAIT_FOR_PLAYERS))
    {
        s_start_gate = XrrStartGate::Off;
        Msg("[xrRazom] start gate: off by xrr_wait_for_players (%s)", why);
        return;
    }
    s_start_gate = XrrStartGate::Armed;
    Msg("[xrRazom] start gate: armed (%s)", why);
}

void xrr_start_gate_world_live()
{
    XrrStartGate armed = XrrStartGate::Armed;
    s_start_gate.compare_exchange_strong(armed, XrrStartGate::NewWorld);
}

bool xrr_start_gate_open()
{
    return s_start_gate == XrrStartGate::Off;
}

bool xrr_start_gate_holds_pause()
{
    const XrrStartGate gate = s_start_gate;
    return gate == XrrStartGate::Holding || gate == XrrStartGate::Prompt;
}

void xrr_start_gate_tick(XrrHost& host, bool live)
{
    XrrStartGate gate = s_start_gate;
    if (gate == XrrStartGate::NewWorld && live)
    {
        // The state first: CanBePaused reads it.
        s_start_gate       = gate = XrrStartGate::Holding;
        s_start_gate_since = Device.dwTimeContinual;
        Device.Pause(TRUE, TRUE, TRUE, "xrr_start_gate");
        g_bDisableAllInput = true;
        Msg("[xrRazom] start gate: holding, world paused=%d", (int)Device.Paused());
    }
    if (gate != XrrStartGate::Holding && gate != XrrStartGate::Prompt) return;

    // Something lifted the pause (a menu closing): the world stays still until the start.
    if (!Device.Paused())
    {
        Device.Pause(TRUE, TRUE, FALSE, "xrr_start_gate");
        Msg("[xrRazom] start gate: pause lifted by something else, re-paused");
    }
    if (gate != XrrStartGate::Holding) return;

    xr_string nick;
    if (!xrr_level_any_peer_in_flight(host, nick))
        start_gate_to_prompt("every peer in");
    else if (Device.dwTimeContinual - s_start_gate_since >= XRR_START_GATE_CEILING_MS)
    {
        Msg("![xrRazom] start gate: %s still loading after %u s — the host starts without them",
            nick.c_str(), XRR_START_GATE_CEILING_MS / 1000);
        start_gate_to_prompt("ceiling");
    }
    else
        start_gate_show_waiting(nick);
}

void xrr_on_load_screen_dismissed()
{
    XrrHost* host = xrr_host();
    if (!host || s_start_gate != XrrStartGate::Prompt) return;
    s_start_gate = XrrStartGate::Off;
    Device.Pause(FALSE, TRUE, TRUE, "xrr_start_gate");
    u32 started = 0;
    XrrPlayerManager* players = host->net.get_player_manager();
    for (const XrrPlayerManager::PeerInfo& info : players->peers())
    {
        if (!players->is_live(info.netid)) continue;
        xrr_join_send_world_start(*host, info.netid, false);
        ++started;
    }
    Msg("[xrRazom] start gate: world started, %u peer(s) started with it", started);
}

void xrr_start_gate_reset()
{
    const XrrStartGate gate = s_start_gate;
    s_start_gate = XrrStartGate::Off;
    s_start_gate_waiting.clear();
    if (gate != XrrStartGate::Holding && gate != XrrStartGate::Prompt) return;
    g_bDisableAllInput = false;
    xrr_level_set_load_status(nullptr);
    Device.Pause(FALSE, TRUE, TRUE, "xrr_start_gate");
    Msg("[xrRazom] start gate: released at session end");
}

void xrr_level_send_peer_request(XrrPeer& peer, u16 gvid, u32 lvid,
                                 const Fvector& pos, const Fvector& angles)
{
    XrrWriter writer;
    writer.w_u16(gvid);
    writer.w_u32(lvid);
    writer.w_vec3(pos);
    writer.w_vec3(angles);
    xrr_send(peer, XrrMsgType::PEER_LEVEL_REQUEST, writer.buf);

    const CGameGraph::CVertex* gv = ai().game_graph().vertex(gvid);
    LPCSTR level_name = *ai().game_graph().header().level(gv->level_id()).name();
    Msg("[xrRazom] Sent PEER_LEVEL_REQUEST to host: level=%s gvid=%u lvid=%u",
        level_name, (u32)gvid, lvid);
}

// Injects M_CHANGE_LEVEL so the host runs its own transition path.
bool xrr_level_handle_peer_request(XrrHost& host, u16 gvid, u32 lvid,
                                   const Fvector& pos, const Fvector& angles,
                                   u64 requester_netid)
{
    // Catches a second peer at the same changer in the same dispatch batch, and a
    // request landing after a host save load committed, whose world is going away.
    if (!xrr_host_transition().settled())
    {
        Msg("[xrRazom] PEER_LEVEL_REQUEST: level change or save load already in flight — dropped");
        return false;
    }

    xr_string waiting_nick;
    if (xrr_level_any_peer_in_flight(host, waiting_nick))
    {
        Msg("! [xrRazom] PEER_LEVEL_REQUEST: transition blocked — waiting for '%s' to finish loading",
            waiting_nick.c_str());
        xrr_world_send_peer_screen_msg(host, requester_netid, XRR_SCREEN_TRANSITION_WAIT, waiting_nick.c_str());
        return false;
    }

    // Wire-controlled gvid: vertex() does not bounds-check.
    if (gvid >= ai().game_graph().header().vertex_count())
    {
        Msg("! [xrRazom] PEER_LEVEL_REQUEST: invalid gvid=%u (vertex_count=%u) — dropped",
            (u32)gvid, (u32)ai().game_graph().header().vertex_count());
        return false;
    }
    const CGameGraph::CVertex* gv = ai().game_graph().vertex(gvid);
    if (!gv) return false;
    LPCSTR level_name = *ai().game_graph().header().level(gv->level_id()).name();

    Msg("[xrRazom] Received PEER_LEVEL_REQUEST: level=%s gvid=%u lvid=%u — injecting M_CHANGE_LEVEL.",
        level_name, (u32)gvid, lvid);

    GameGraph::_GRAPH_ID gid = static_cast<GameGraph::_GRAPH_ID>(gvid);
    NET_Packet packet;
    packet.w_begin(M_CHANGE_LEVEL);
    packet.w(&gid, sizeof(gid));
    packet.w(&lvid, sizeof(lvid));
    packet.w_vec3(pos);
    packet.w_vec3(angles);
    // Dispatched inline (psNET_direct_connect): the whole transition has run
    // by the time Send returns.
    Level().Send(packet, net_flags(TRUE));
    return true;
}

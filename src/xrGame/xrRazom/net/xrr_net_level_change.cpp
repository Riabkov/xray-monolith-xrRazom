#include "stdafx.h"
#include "pch_script.h"
#include "xrr_net_manager.h"
#include "xrr_net_level_change.h"
#include "xrr_host_transition.h"
#include "xrr_rpc_join.h"           // TRANSITION_PENDING notice pair
#include "xrr_rpc_world.h"          // PEER_SCREEN_MSG (transition refusal notice)
#include "xrr_rpc_monster_ability.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_engine_bridge.h"
#include "../core/xrr_id_space.h"   // peer_capture_frontier (pre-gear capture)
#include "../player/xrr_player_sync.h"
#include "../sync/xrr_trade_sync.h"
#include "../sync/xrr_npc_lock.h"
#include "../sync/xrr_container_sync.h"
#include "../sync/xrr_destroyable_sync.h"
#include "../sync/xrr_mirror_map.h"   // xrr_adopt_fallback_new_entry (world-entry reset)
#include "../sync/xrr_artifact_sync.h"
#include "../sync/xrr_world_items.h"
#include "../sync/xrr_world_objects.h"
#include "../sync/xrr_world_seed.h"
#include "../sync/xrr_physics_sync.h"
#include "../sync/xrr_heli_sync.h"
#include "../sync/xrr_tag_sync.h"
#include "../sync/xrr_pda_sync.h"
#include "../sync/xrr_zone_state_sync.h"
#include "ai_space.h"
#include "game_graph.h"
#include "Level.h"
#include "UIGameCustom.h"
#include "ui/UIDialogWnd.h"
#include "saved_game_wrapper.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "alife_graph_registry.h"
#include "xrServer_Objects_ALife_Monsters.h"  // CSE_ALifeCreatureActor
#include <cmath>

// The host's one in-flight level transition. A file static rather than eight
// XrrNetManager members reset from four different seams; the two net TUs that
// drive it reach it through xrr_host_transition().
static XrrHostTransition s_host_transition;

XrrHostTransition& xrr_host_transition() { return s_host_transition; }
void xrr_host_transition_reset()         { s_host_transition.reset(); }

void XrrHostTransition::begin()
{
    m_post_transition  = true;
    m_in_flight        = true;   // drop further changer requests until live
    m_resume_at        = 0;      // on_level_live arms the real deadline
    // The peers we just told to transition are about to report their final
    // state; keep the live PeerDb across the world reload so it survives.
    m_peerdb_keep_live = true;
}

bool XrrHostTransition::on_level_live(u32 now)
{
    if (!m_post_transition) return false;
    m_resume_at       = now + XRR_TRANSITION_SETTLE_MS;
    m_post_transition = false;
    m_in_flight       = false;
    return true;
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

void XrrHostTransition::drop_conn(HSteamNetConnection conn)
{
    m_deferred_client_ready.erase(
        std::remove_if(m_deferred_client_ready.begin(), m_deferred_client_ready.end(),
                       [conn](const XrrRawMessage& m) { return m.sender == conn; }),
        m_deferred_client_ready.end());
}

u8 XrrHostTransition::redirects(u64 netid) const
{
    auto it = m_client_ready_redirects.find(netid);
    return it == m_client_ready_redirects.end() ? u8(0) : it->second;
}

void XrrHostTransition::note_redirect(u64 netid)
{
    u8& n = m_client_ready_redirects[netid];
    if (n < 0xFF) ++n;
}

void XrrHostTransition::clear_redirects(u64 netid)
{
    m_client_ready_redirects.erase(netid);
}

void XrrHostTransition::queue_save_load_notify(XrrPendingSaveLoadNotify&& n)
{
    m_save_load_notify.push_back(std::move(n));
}

bool XrrHostTransition::save_load_notify_pending(u64 netid) const
{
    for (const XrrPendingSaveLoadNotify& n : m_save_load_notify)
        if (n.netid == netid) return true;
    return false;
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
    m_post_transition  = false;
    m_in_flight        = false;
    m_resume_at        = 0;
    m_notice_sent      = false;
    m_peerdb_keep_live = false;
    m_deferred_client_ready.clear();
    m_client_ready_redirects.clear();
    m_save_load_notify.clear();
}

// ── Per-level sync cache clear ───────────────────────────────────────────────
// Reusable between on_host_level_change (host) and handle_load_level (peer).
// Does NOT touch mirrors, dummy maps, or broadcast state — callers handle
// those separately (m_mirrors.begin_level_teardown, on_level_objects_removed).

void XrrNetManager::clear_level_sync_state()
{
    xrr_clear_synced_containers();
    m_npc_inv_queue.clear();
    xrr_clear_pending_npc_lock();
    m_online_bulk.reset();
    xrr_trade_sync_clear();
    xrr_npc_lock_clear();
    xrr_destroyed_clear();
    xrr_artifact_sync_clear();
    xrr_world_items_reset_maps();   // per-entry state + diag census (no entity release)
    xrr_world_objects_reset_maps(); // drops world-object accumulator + fixup queue
    xrr_physics_sync_reset();
    xrr_corpse_sync_reset();        // drops tracked corpses (host) — re-scanned after transition
    xrr_heli_sync_reset();          // drops heli registry + snapshots + pending events
    xrr_tags_clear();               // co-op ping tags (host ids + spot coords are per-level)
}

// ── Engine bridge: level-transition intercept ────────────────────────────────
// Called from CALifeUpdateManager::change_level. Returns true when the caller
// must abort the local transition (peer forwarded the request to the host).

bool xrr_intercept_level_change(u16 gvid, u32 lvid,
                                const Fvector& pos, const Fvector& angles)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr) return false;

    // Peer: forward request to host instead of transitioning locally.
    // Skip when host_directed_level_change — that means we're executing a
    // transition triggered by LOAD_LEVEL from the host, not a local level
    // changer contact.
    if (!mgr->is_host() && mgr->is_session_active()
        && !mgr->host_directed_level_change())
    {
        // Mid-join, behind the load screen, a changer contact is the blind actor
        // standing in one, not real intent. Dropped, not deferred: a queued
        // request would fire a stale group transition once the hold lifts —
        // stepping out and back in after release re-triggers it normally.
        if (mgr->pending_world_sync())
        {
            Msg("! [xrRazom] PEER_LEVEL_REQUEST suppressed — load-screen hold active");
            return true;
        }
        xrr_level_send_peer_request(mgr, gvid, lvid, pos, angles);
        return true;
    }
    mgr->set_host_directed_level_change(false);

    // Readiness barrier: never pull the world out from under a peer that is
    // still loading into the current one. Refused, not queued — the host walks
    // into the changer again once the peer reports in. A scripted change_level_now
    // refused here is dropped, hence the loud line.
    xr_string waiting_nick;
    if (mgr->is_host() && mgr->is_session_active() && xrr_level_any_peer_in_flight(mgr, waiting_nick))
    {
        Msg("! [xrRazom] transition blocked — waiting for '%s' to finish loading",
            waiting_nick.c_str());
        mgr->queue_join_notice(waiting_nick.c_str(), "waiting", waiting_nick.c_str());
        // Seam A/A2 announced this transition at the Lua accept, before the engine
        // ever reached here — those peers are faded and input-locked with no
        // LOAD_LEVEL coming. Retract before the abort clears the latch that says
        // a notice went out.
        if (xrr_host_transition().consume_notice_sent())
            xrr_join_notify_transition_cancel(mgr);
        xrr_host_transition().abort();   // the refusal leaves no latch behind
        return true;
    }

    // Co-op suppresses pause, so a REMOTE-initiated transition can land while a
    // dialog (changer confirm, inventory) is still shown. Vanilla never unloads
    // with a live dialog: teardown skips StopMenu, leaking the UI cursor
    // 'shown' state into the next level — close shown dialogs before reload.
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

    // Host: broadcast LOAD_LEVEL to all peers. target_angles drives the
    // heading-aware forward fan that places peers clear of the reciprocal
    // changer (away from a mid-load bounce).
    mgr->on_host_level_change(gvid, lvid, pos, angles);
    return false;
}

// ── Engine bridge: join-flow actor start-level override ─────────────────────
// Body moved out of Level_start.cpp (engine file keeps one bridge call).
// When a pending join target is armed, move the actor's alife start vertex/
// position to the host-directed level before SLS_Default populates the world.

void xrr_override_actor_level()
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->pending_join().has()) return;
    if (!ai().get_alife()) return;

    CSE_ALifeDynamicObject* obj = ai().alife().objects().object(0, true);
    if (!obj) return;
    CSE_ALifeCreatureActor* actor = smart_cast<CSE_ALifeCreatureActor*>(obj);
    if (!actor) return;

    const XrrPendingJoin& pj = mgr->pending_join();
    u32   gvid = pj.gvid();
    u32   lvid = pj.lvid();
    float x    = pj.x();
    float y    = pj.y();
    float z    = pj.z();

    GameGraph::_GRAPH_ID old_gvid = actor->m_tGraphID;
    GameGraph::_GRAPH_ID new_gvid = static_cast<GameGraph::_GRAPH_ID>(gvid);

    CALifeGraphRegistry& graph = const_cast<CALifeGraphRegistry&>(ai().alife().graph());

    // Move actor from fake_start vertex to target level vertex in the graph registry.
    // Without this, setup_current_level() won't find the actor when populating the
    // new m_level — the actor stays offline and never net_Spawns.
    graph.remove(actor, old_gvid);
    actor->m_tGraphID = new_gvid;
    actor->m_tNodeID  = lvid;
    actor->o_Position.set(x, y, z);
    // Health rides via the CSE, winning the reinit race by construction:
    // CEntityAlive::net_Spawn calls reinit() before CEntity::net_Spawn's
    // SetfHealth. FLOORED ALIVE always — a <=0 spawn stamps m_level_death_time,
    // breaking AlreadyDie/KillEntity; join-into-death defers to update()'s kill seam.
    const float join_hp = pj.health();
    mgr->set_join_died(join_hp <= 0.f);
    actor->set_health(_max(join_hp, 0.01f));
    graph.reinitialize_level(ai().alife().objects());
    graph.add(actor, new_gvid);

    Msg("[xrRazom] Actor start level overridden: gvid=%u lvid=%u pos=(%.1f,%.1f,%.1f) hp=%.3f%s",
        gvid, lvid, x, y, z, actor->get_health(),
        mgr->join_died() ? " (joined dead — kill deferred to world-live)" : "");

    mgr->pending_join().clear();

    // LOAD_LEVEL set host_directed_level_change to suppress re-forwarding the
    // peer's ChangeLevel. This boot places the actor by graph-move, not
    // ChangeLevel, so CALifeUpdateManager::change_level's reset never fires —
    // without this the flag stays stuck true and blocks the next PEER_LEVEL_REQUEST.
    mgr->set_host_directed_level_change(false);
}

// ── Engine bridge: join-flow peer gear injection ───────────────────────────
// Runs inside CLevel::net_start2, between the actor start-level override and
// SLS_Default. See XrrPendingRestore::inject_at_world_create for why this is
// the only window (the actor's children list is consumed when it goes online).

void xrr_inject_peer_gear()
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || mgr->is_host()) return;

    // New world, new generator. Must precede the stash apply below so a lease
    // reserved into THIS generator is stamped with THIS generation — the stamp
    // is what stops peer_clear_lease_pool freeing a stale pool into a world
    // that was swapped underneath it (vfFreeID heap corruption).
    xrr::idspace::peer_note_world_built();

    // Capture the virgin frontier HERE, unconditionally: the one instant the
    // generator holds exactly its bootstrap allocation (all.spawn loaded,
    // SLS_Default and gear injection not yet run). The old world-ready capture
    // site counted adopted ids as the peer's own, shrinking the lease pool until it starved.
    xrr::idspace::peer_capture_frontier("peer bootstrap (pre-gear)");

    // Ghost sweep MUST run here, before lease/seed/gear (they adopt into the
    // freed ids) and before SLS_Default's first online switch — after that,
    // sweeping releases ONLINE ghosts, reopening the doomed-CObject window this
    // seam closes. Session-gated: in SOLO a stale sweep would delete saveable objects.
    if (xrr_is_peer_session())
    {
        // Once per world entry, ahead of every adopt: close the previous
        // entry's adopt-fallback tally and re-arm the divergence alarm.
        // Unconditional — a DETACH-born world has no stash but is still a new
        // entry.
        xrr_adopt_fallback_new_entry();
        xrr_peer_apply_static_live_set();
    }

    // Reserve the LOAD_LEVEL lease into THIS generator before gear injection and
    // the first update, so every fresh mint draws the pool — nothing lands in
    // the host's window, unlike when pool-less mints rode CLIENT_READY.
    // Unconditional: a transition with no bundle still needs its pool.
    xrr::idspace::peer_apply_stashed_lease();

    // World seed AFTER the lease apply — see the twin seam in set_game_loaded
    // for the ordering rationale. Both seams idempotent, first one wins.
    xrr::worldseed::peer_apply_stashed_seed();

    if (!mgr->pending_restore().has_pending()) return;
    mgr->pending_restore().inject_at_world_create();
}

void XrrNetManager::reset_level_state()
{
    // Mirror NPCs skip deferred release (flCanSave=FALSE; net_Stop/Unload frees
    // them for free). Two-phase teardown: drop weapon/torch/prop tracking now,
    // but keep the mirror/dummy id maps until on_level_objects_removed() —
    // emptying early ungates xrr_is_mirror_npc() on a live, undriven AI -> CTD.
    m_mirrors.begin_level_teardown();
    clear_level_sync_state();
    m_pending_restore.clear();

    // Peer load-screen hold: re-arm closed for the level we're entering. The
    // cross-level branch in handle_load_level re-sets m_pending_world_sync after
    // this; the host's broadcast-settle fields are intentionally left untouched
    // (on_host_level_change manages them).
    m_pending_world_sync = false;
    m_join_bulk_received = false;
    m_join_complete      = false;   // peer must wait for the NEW level's JOIN_PRE_COMPLETE

    // Deferred CLIENT_READYs reference the OLD level's world — replaying them
    // after a transition/save-load would sync a peer against stale state. And a
    // peer latches the TRANSITION_PENDING dedup without ever consuming it (seam C
    // is host-only), so a stale one would mute the first seam C after a re-host.
    xrr_host_transition().reset_for_level();
}

// ── Level teardown, phase 2 ──────────────────────────────────────────────
// Bridge target for xrr_on_level_objects_removed(), called from net_Stop right
// after remove_objects() destroys every live CObject — only now is it safe to
// drop the mirror/dummy id maps (see reset_level_state); idempotent across every net_Stop path.

void XrrNetManager::on_level_objects_removed()
{
    const size_t mirrors = m_mirrors.client_ids().size();
    const size_t dummies = m_dummies.client_ids().size();
    m_mirrors.clear();
    m_dummies.clear();
    // Phase-2 purge of the peer-destroy queue: the bulk destroy that just ran
    // refilled it with the dead world's ids AFTER reset_maps' phase-1 purge
    // (see xrr_world_items.h — recycled-id wrongful releases otherwise).
    xrr_world_items_drop_stale_peer_destroys();
    // Zone states cached against ids of the world that just died — cleared here
    // rather than in clear_level_sync_state so quit-to-menu and save-load are
    // covered too.
    XrrZoneStateSync::reset();
    // Peer monster-ability FX: raw CParticlesObject* and in-flight gravi waves
    // keyed to the world that just died. Cleared here rather than in
    // end_session so a level transition — which keeps the session alive — is
    // covered too; a surviving timed particle is a dangling free next tick.
    xrr_cleanup_monster_ability_effects();
    if (mirrors || dummies)
        Msg("[xrRazom] level objects removed — dropped %u mirror + %u dummy registrations",
            (u32)mirrors, (u32)dummies);
}

// ── Host-initiated level transition ──────────────────────────────────────────
// Called from CALifeUpdateManager::change_level() BEFORE the engine unloads
// the current level. Broadcasts LOAD_LEVEL to every peer and resets per-level
// broadcast state. Proxies need no deferred release — see the note at step 1.

void XrrNetManager::on_host_level_change(u16 target_gvid, u32 target_lvid,
                                         const Fvector& target_pos,
                                         const Fvector& target_angles)
{
    // Consume the accept-time notice latch (seams A/B) for this transition,
    // whether or not we have peers — a stale latch must not survive into the
    // next transition's dedup check.
    XrrHostTransition& tr = xrr_host_transition();
    const bool notice_already_sent = tr.consume_notice_sent();

    if (!m_is_host || m_players.peers().empty())
    {
        // No broadcast, so no transition to track: leave neither the in-flight
        // gate nor the notice latch set behind us.
        tr.abort();
        return;
    }

    // Resolve level name from game vertex.
    const CGameGraph::CVertex* gv = ai().game_graph().vertex(target_gvid);
    LPCSTR level_name = *ai().game_graph().header().level(gv->level_id()).name();

    Msg("[xrRazom] Host level change -> %s.  Broadcasting LOAD_LEVEL to %u peers.",
        level_name, (u32)m_players.peers().size());

    // Seam C: fade notice for host-initiated transitions untouched by seams A
    // (_G.ChangeLevel wrap), A2 (ui_sr_teleport map-edge accept) or B
    // (peer-initiated PEER_LEVEL_REQUEST) — the one host choke point they all
    // reach. Skipped when an earlier seam already latched the notice.
    if (!notice_already_sent)
    {
        Msg("[xrRazom] transition pending (seam C: host-initiated, no Lua wrap) "
            "-> notifying %u peers", (u32)m_players.peers().size());
        xrr_join_notify_transition_pending(this);
        // Our own send re-latched; clear it so the NEXT transition's dedup
        // starts clean (this transition is already being announced).
        tr.consume_notice_sent();
    }

    // Same-level ChangeLevel (e.g. a debug PDA teleport) respawns the actor
    // EMPTY; cross-level reloads the peer's autosave with inventory intact.
    // Ship the bundle only on same-level, as an additive reconciliation —
    // sending it cross-level would race the engine's own reload into duplicates.
    const bool same_level =
        g_pGameLevel && (0 == xr_strcmp(level_name, Level().name().c_str()));

    // ── 1. Broadcast LOAD_LEVEL to each peer (heading-aware forward fan) ──────

    // A changer drops the actor at target_pos facing target_angles; the
    // reciprocal changer sits BEHIND that facing. The old blind ring could
    // offset a peer straight back through it, bouncing the group mid-load via a
    // stray PEER_LEVEL_REQUEST — offsetting FORWARD instead is safe by construction.
    Fvector fwd;   fwd.setHP(target_angles.y, 0.f);
    const Fvector right{ fwd.z, 0.f, -fwd.x };
    const float kForward = 0.6f;   // push past the doorway, clear of the changer
    const float kLateral = 0.7f;   // abreast spacing (~capsule width, no overlap)
    const int   peer_n   = static_cast<int>(m_players.peers().size());

    int peer_idx = 0;
    for (const auto& peer : m_players.peers())
    {
        xr_string nick = m_players.peer_nickname(peer.netid);
        PeerPlayerData* pd = m_peer_db.find(nick.c_str());
        pcstr faction = (pd && !pd->faction.empty()) ? pd->faction.c_str() : "";

        // Center the fan: lateral runs from -(n-1)/2 .. +(n-1)/2 steps.
        const float lateral = (peer_idx - (peer_n - 1) * 0.5f) * kLateral;
        const float ox = fwd.x * kForward + right.x * lateral;
        const float oz = fwd.z * kForward + right.z * lateral;
        Fvector peer_pos{ target_pos.x + ox, target_pos.y, target_pos.z + oz };

        if (pd)
        {
            pd->last_level = level_name;
            // Keep last_pos in sync with last_level: change_level()'s autosave
            // runs before the peer can send PLAYER_STATE from the new level, so
            // without this the sidecar pairs the new level with stale coords and
            // the peer reloads under the map. Store the fanned arrival, not target.
            pd->last_pos   = peer_pos;
        }

        // No deferral needed here (unlike save-load): ids mint before
        // change_level()'s autosave, and flCanSave=FALSE excludes them from it.
        // Health rides even cross-level (no bundle) so the peer's world-create
        // seed doesn't fall back to full HP and heal on every transition.
        xrr_level_send_load_level(this, peer.netid, level_name, target_lvid, target_gvid,
                                  peer_pos.x, peer_pos.y, peer_pos.z,
                                  faction, /*with_seed=*/same_level,
                                  same_level ? pd : nullptr, XRR_LOAD_TRANSITION,
                                  pd ? pd->health : 1.f);
        ++peer_idx;
    }

    // Proxies need no deferred release: they spawn flCanSave=FALSE (never
    // serialized) and the engine's net_Stop/Unload frees the live CObjects on
    // transition. Fresh proxies are spawned when peers re-send CLIENT_READY.

    // ── 2. Clear level-specific tracking state ────────────────────────────────

    reset_level_state();

    // ── 3. Allow sync_join_all to re-run on the new level's CLIENT_READY ──────

    for (const auto& peer : m_players.peers())
        m_players.clear_ready(peer.netid);

    // ── 4. Reset broadcast state (host never calls set_game_loaded(false)
    //       during its own transition — this is the only place). ───────────────

    m_game_loaded = false;
    m_ai_broadcast.reset();
    m_phys_broadcast.reset();
    m_corpse_broadcast.reset();
    xrr_player_sync_reset();

    // Mark a transition in progress so set_game_loaded(true) arms the broadcast
    // settle when the host's new level goes live (distinguishes transition from
    // initial join). Closes the changer gate and keeps the live PeerDb.
    tr.begin();

    Msg("[xrRazom] Host level change: broadcast done, state reset for %s.", level_name);
}

// ── Host in-game save load ─────────────────────────────────────────────────
// Engine bridge: readiness barrier in front of M_LOAD_GAME / M_RELOAD_GAME
// (menu dialog, quickload, death-screen load, and a peer's delegated
// death-screen load). No-op outside a live host session — baseline SP path unchanged.

bool xrr_block_host_save_load()
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host() || !mgr->is_session_active())
        return false;

    xr_string waiting_nick;
    if (!xrr_level_any_peer_in_flight(mgr, waiting_nick))
        return false;

    Msg("! [xrRazom] save load blocked — waiting for '%s' to finish loading",
        waiting_nick.c_str());
    mgr->queue_join_notice(waiting_nick.c_str(), "waiting", waiting_nick.c_str());
    return true;
}

// Called before M_LOAD_GAME / M_RELOAD_GAME processing. Loads the target
// save's .xrr_peers sidecar: LOAD_LEVEL (+inventory) to peers found in it,
// SESSION_RESET(reason=1) to peers without data. Exception: a peer still on
// the faction/loadout screen is kept — its later PEER_CHARACTER_SELECT resumes against the loaded world.

void xrr_level_on_host_save_load(XrrNetManager* mgr, pcstr save_name)
{
    if (!mgr->is_host())
        return;

    if (!save_name || !save_name[0])
        return;

    // A deliberate save load always replaces PeerDb wholesale — a flag left
    // armed by an in-flight level transition must not skip this load's reread.
    // Consumed for the disarm, not for the answer.
    xrr_host_transition().consume_peerdb_keep_live();

    // Before any early return below: a previous save-load that never reached the
    // alife-load seam must not replay its placement into this world.
    xrr_host_transition().clear_save_load_notify();

    if (mgr->get_player_manager()->peers().empty())
    {
        // No peers connected, but the world is switching saves — PeerDb and
        // per-level registries must follow anyway. Without this: load A (with
        // sidecar) -> load B (without, clears PeerDb) -> load A again leaves
        // PeerDb empty, mis-routing the next joiner to the faction screen.
        mgr->reset_level_state();
        XrrPdaSync::on_world_reload();   // spot ids die with the world (join-bulk leak otherwise)
        xrr_released_statics_clear();    // tombstones die with it too (stale join replay otherwise)
        xrr_level_on_alife_load(mgr, save_name, /*loaded_from_save=*/true);
        Msg("[xrRazom] on_host_save_load: no peers — PeerDb refreshed from '%s' (%s)",
            save_name, mgr->peer_db().empty() ? "no sidecar/empty" : "entries loaded");
        return;
    }

    // ── 1. Load the target save's sidecar into a temporary PeerDb ────────────

    XrrPeerDb save_db;
    save_db.load(save_name);

    // ── 2. Resolve the save's target level ───────────────────────────────────

    if (!CSavedGameWrapper::saved_game_exist(save_name))
    {
        Msg("[xrRazom] on_host_save_load: save '%s' not found — skipping peer notify", save_name);
        return;
    }

    CSavedGameWrapper wrapper(save_name);
    LPCSTR level_name = wrapper.level_name();

    // Anchor gvid/lvid + fallback pos on the ACTOR's saved location (where the
    // host loads in) — a peer without a usable saved position lands next to
    // it. Scanning for any vertex on the level can land outside the playable
    // area, past map-edge restrictors; the wrapper's actor fields are valid whenever level_name resolved.
    const CGameGraph::SLevel& lvl = ai().game_graph().header().level(level_name);
    GameGraph::_GRAPH_ID best_gvid   = wrapper.actor_graph_id();
    u32                  best_lvid   = wrapper.actor_node_id();
    Fvector              fallback_pos = wrapper.actor_position();
    if (best_gvid >= ai().game_graph().header().vertex_count()
        || ai().game_graph().vertex(best_gvid)->level_id() != lvl.id())
    {
        // Degenerate save header — old behaviour: first vertex on the level.
        best_gvid = GameGraph::_GRAPH_ID(-1);
        GameGraph::_GRAPH_ID n = ai().game_graph().header().vertex_count();
        for (GameGraph::_GRAPH_ID i = 0; i < n; ++i)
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
        (u32)mgr->get_player_manager()->peers().size(), save_db.empty() ? "empty" : "present");

    // ── 3. Notify each peer (deferred to the alife-load seam, see below) ─────

    int peer_idx = 0;

    for (const auto& peer : mgr->get_player_manager()->peers())
    {
        xr_string nick = mgr->get_player_manager()->peer_nickname(peer.netid);
        PeerPlayerData* pd = save_db.find(nick.c_str());

        if (pd)
        {
            pcstr faction = pd->faction.empty() ? "" : pd->faction.c_str();

            // Use the peer's saved position only when captured on the level
            // this save loads into — sidecar entries carry over across
            // re-saves for a peer not connected at save time, so last_pos can
            // belong to a different level and strand the peer (as the join path guards).
            const bool saved_pos_valid = pd->last_level == level_name
                                      && pd->last_pos.magnitude() > 0.1f;
            Fvector spawn_pos = saved_pos_valid ? pd->last_pos : fallback_pos;
            if (!saved_pos_valid)
                Msg("[xrRazom] on_host_save_load: '%s' saved pos unusable (last_level='%s', loading '%s') — spawning at host save position",
                    nick.c_str(), pd->last_level.c_str(), level_name);

            // Slight XZ spread for multiple peers, kept tight (0.5m) so a peer
            // near a level changer isn't pushed across its boundary into a
            // mid-load bounce. No changer heading here (unlike the forward fan
            // in on_host_level_change) — last_pos is where the peer actually stood.
            const float angle = peer_idx * 2.09f;
            spawn_pos.x += std::cos(angle) * 0.5f;
            spawn_pos.z += std::sin(angle) * 0.5f;

            // Two LOAD_LEVELs: this one carries NO bundle, only firing
            // fresh_rejoin (DETACH) so the peer drops the discarded world. The
            // bundle defers to the alife-load seam (XrrPendingRestore): ids minted
            // here collide with ones the save reclaims. Health rides, seeding net_start2.
            xrr_level_send_load_level(mgr, peer.netid, level_name, best_lvid, best_gvid,
                                      spawn_pos.x, spawn_pos.y, spawn_pos.z,
                                      faction, /*with_seed=*/false,
                                      /*pd=*/nullptr, XRR_LOAD_SAVE_LOAD_DETACH,
                                      pd->health);

            XrrPendingSaveLoadNotify n;
            n.netid      = peer.netid;
            n.nick       = nick;
            n.level_name = level_name;
            n.faction    = faction;
            n.lvid       = best_lvid;
            n.gvid       = best_gvid;
            n.pos        = spawn_pos;
            xrr_host_transition().queue_save_load_notify(std::move(n));
            ++peer_idx;

            Msg("[xrRazom] on_host_save_load: detach LOAD_LEVEL sent to '%s' (netid=%llu) — "
                "%u-item bundle deferred to the alife-load seam",
                nick.c_str(), peer.netid, (u32)pd->inventory.size());
        }
        else
        {
            // Pending joiner: connected but never in-game (has_character flips
            // only in handle_peer_character_select/handle_client_ready). Keep
            // the connection — nothing to reconcile, and its eventual
            // PEER_CHARACTER_SELECT is built live against the loaded save's world.
            const PeerPlayerData* cur = mgr->peer_db().find(nick.c_str());
            if (cur && !cur->has_character)
            {
                Msg("[xrRazom] on_host_save_load: keeping pending peer '%s' (netid=%llu) — no character yet",
                    nick.c_str(), peer.netid);
                continue;
            }

            // No sidecar data for this peer — disconnect with reason.
            XrrWriter w;
            w.w_u8(1);  // reason: no peer data in loaded save
            mgr->send_rpc_to(peer.netid, XrrMsgType::SESSION_RESET, w.buf);

            Msg("[xrRazom] on_host_save_load: SESSION_RESET (no data) sent to '%s' (netid=%llu)",
                nick.c_str(), peer.netid);
        }
    }

    // Proxies need no deferred release: they spawn flCanSave=FALSE (never
    // serialized — the loaded save contains none) and the load's net_Stop/Unload
    // frees the live CObjects. Fresh proxies spawn on peer CLIENT_READY.

    // ── 4. Clear level-specific tracking state ───────────────────────────────

    mgr->reset_level_state();

    // Spot-sync bookkeeping is keyed on alife ids of the discarded world;
    // clear_level_sync_state skips it (spots span transitions within one
    // world), but a save load replaces the world entirely — left stale, old
    // entries would ride the join bulk and attach to arbitrary new objects.
    XrrPdaSync::on_world_reload();

    // Same reasoning for released-statics tombstones: a release recorded in
    // the discarded timeline isn't a fact in the loaded world — a save taken
    // before the release still has the object, and join replay would kill the
    // peer's correctly-seeded copy. Transitions keep the list (continuous timeline).
    xrr_released_statics_clear();

    // ── 5. Allow sync_join_all to re-run on CLIENT_READY after reload ────────

    for (const auto& peer : mgr->get_player_manager()->peers())
        mgr->get_player_manager()->clear_ready(peer.netid);

    // ── 6. Reset broadcast state ────────────────────────────────────────────
    // Don't set m_game_loaded = false: same-level QuickLoad never fires
    // actor_on_first_update, so it'd stay false forever, gating dispatch_pending.
    // Cross-level calls set_game_loaded(true) there anyway; doing it here is idempotent.

    mgr->ai_broadcast().reset();
    mgr->phys_broadcast().reset();
    mgr->corpse_broadcast().reset();
    xrr_player_sync_reset();
    // Zeroes the deadline for the no-transition case (a save-load landing inside
    // a still-running settle window); when a transition IS pending,
    // set_game_loaded(true) below re-arms it on the next line.
    xrr_host_transition().clear_settle_deadline();
    mgr->set_game_loaded(true);   // keeps dispatch gate open

    // ── 7. Reload PeerDb from sidecar, preserving live connection state ──────
    // Canonical world-reload (re-run by the xrr_on_alife_load seam once the
    // engine finishes loading — idempotent: same sidecar, same rebind).

    xrr_level_on_alife_load(mgr, save_name, /*loaded_from_save=*/true);

    Msg("[xrRazom] on_host_save_load: state reset complete for save '%s'.", save_name);
}

// ── PeerDb world seam ───────────────────────────────────────────────────
// THE single PeerDb (re)load point: xrr_on_alife_load for every world
// creation, plus xrr_level_on_host_save_load step 7. The .xrr_peers sidecar is the
// single source of truth, mutated on disk only at save creation (xrr_on_alife_save).

void xrr_level_on_alife_load(XrrNetManager* mgr, pcstr game_name, bool loaded_from_save)
{
    const bool keep_live = xrr_host_transition().consume_peerdb_keep_live();

    if (keep_live)
    {
        // Host level transition: the live PeerDb is the sidecar plus whatever
        // the departing peers reported in the gap, so it is a superset. Falling
        // through to the reload here is what silently threw away every m_data
        // harvest and every pstor leave-flush across a transition.
        Msg("[xrRazom][PeerDb] level transition — keeping live entries "
            "(sidecar reload skipped)");
    }
    else
    {
        mgr->peer_db().clear();
        if (loaded_from_save && game_name && game_name[0])
            mgr->peer_db().load(game_name);
    }

    // Re-bind live connections to their sidecar entries. Peers without an
    // entry (pending joiners, SESSION_RESET targets) simply don't match —
    // sidecars only carry has_character peers. No-op in solo / on peers.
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

// ── Deferred save-load notify (second half of the host save-load) ───────
// Runs from xrr_on_alife_load, after xrr_level_on_alife_load() re-reads the
// sidecar into PeerDb — so the ids minted for the bundle come from the
// generator of the world that is now actually loaded.

void xrr_level_flush_save_load_notify(XrrNetManager* mgr)
{
    xr_vector<XrrPendingSaveLoadNotify> pending;
    if (!xrr_host_transition().take_save_load_notify(pending)) return;

    for (const XrrPendingSaveLoadNotify& n : pending)
    {
        PeerPlayerData* pd = mgr->peer_db().find(n.nick.c_str());
        if (!pd)
        {
            // The sidecar re-read disagrees with the pre-load probe. Leave the
            // peer waiting rather than send a bundle we cannot key — its
            // connection is live and its next CLIENT_READY re-enters the join flow.
            Msg("! [xrRazom] save-load notify: no PeerDb entry for '%s' after the load — "
                "LOAD_LEVEL skipped", n.nick.c_str());
            continue;
        }

        // authoritative_replace=true: this is the loaded save's COMPLETE
        // inventory, and it is also what routes the peer to its fresh-rejoin
        // path (handle_load_level's fresh_rejoin) rather than a ChangeLevel.
        xrr_level_send_load_level(mgr, n.netid, n.level_name.c_str(), n.lvid, n.gvid,
                                  n.pos.x, n.pos.y, n.pos.z,
                                  n.faction.c_str(), /*with_seed=*/true, pd,
                                  XRR_LOAD_SAVE_LOAD, pd->health);

        Msg("[xrRazom] save-load notify: LOAD_LEVEL sent to '%s' (netid=%llu) with %u inv items "
            "— minted against the LOADED world", n.nick.c_str(), n.netid,
            (u32)pd->inventory.size());
    }
}

// ── Readiness barrier ───────────────────────────────────────────────────────
// Both gates that can pull the world out from under a joining peer — the host's
// own changer contact and a peer's request — ask this first.

bool xrr_level_any_peer_in_flight(XrrNetManager* mgr, xr_string& out_nick)
{
    for (const XrrPlayerManager::PeerInfo& p : mgr->get_player_manager()->peers())
    {
        const PeerPlayerData* pd = mgr->peer_db().find(p.nickname.c_str());
        if (!pd || !pd->has_character) continue;
        if (mgr->get_player_manager()->is_ready(p.netid)) continue;
        out_nick = p.nickname;
        return true;
    }
    return false;
}

// ── Peer-initiated level transition ─────────────────────────────────────────
// Peer → host: forward level-changer target to the host so it can initiate
// a group transition via the normal on_host_level_change path.

void xrr_level_send_peer_request(XrrNetManager* mgr, u16 gvid, u32 lvid,
                                 const Fvector& pos, const Fvector& angles)
{
    XrrWriter w;
    w.w_u16(gvid);
    w.w_u32(lvid);
    w.w_f32(pos.x);
    w.w_f32(pos.y);
    w.w_f32(pos.z);
    w.w_f32(angles.x);
    w.w_f32(angles.y);
    w.w_f32(angles.z);
    mgr->send_to_host_reliable(XrrMsgType::PEER_LEVEL_REQUEST, w.buf);

    const CGameGraph::CVertex* gv = ai().game_graph().vertex(gvid);
    LPCSTR level_name = *ai().game_graph().header().level(gv->level_id()).name();
    Msg("[xrRazom] Sent PEER_LEVEL_REQUEST to host: level=%s gvid=%u lvid=%u",
        level_name, (u32)gvid, lvid);
}

// Host-side: inject M_CHANGE_LEVEL into the local engine pipeline so the
// existing on_host_level_change hook fires naturally.

bool xrr_level_handle_peer_request(XrrNetManager* mgr, u16 gvid, u32 lvid,
                                   const Fvector& pos, const Fvector& angles,
                                   HSteamNetConnection requester)
{
    if (!mgr->is_host()) return false;

    // A change is already broadcast and not yet live — drop extra requests
    // until it completes. Catches a second peer hitting the same changer in the
    // same dispatch batch: the first request's Send closed the gate inline.
    // A request queued THROUGH the load is dropped earlier by set_game_loaded's purge.
    if (xrr_host_transition().in_flight())
    {
        Msg("[xrRazom] PEER_LEVEL_REQUEST: level change already in flight — dropped");
        return false;
    }

    // Same readiness barrier the host's own changer contact hits in
    // xrr_intercept_level_change; the requester is the only one who needs to
    // hear about it, so the refusal goes to its screen alone.
    xr_string waiting_nick;
    if (xrr_level_any_peer_in_flight(mgr, waiting_nick))
    {
        Msg("! [xrRazom] PEER_LEVEL_REQUEST: transition blocked — waiting for '%s' to finish loading",
            waiting_nick.c_str());
        const u64 requester_netid = mgr->get_player_manager()->netid_by_conn(requester);
        if (requester_netid)
            xrr_world_send_peer_screen_msg(mgr, requester_netid, 2, waiting_nick.c_str());
        return false;
    }

    // Wire-controlled gvid — bounds-check before vertex() (same guard as
    // xrr_teleport_apply_filtered) or a malformed packet OOB-reads the graph.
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
    NET_Packet p;
    p.w_begin(M_CHANGE_LEVEL);
    p.w(&gid, sizeof(gid));
    p.w(&lvid, sizeof(lvid));
    p.w_vec3(pos);
    p.w_vec3(angles);
    // Dispatched inline: psNET_direct_connect routes Send straight into
    // xrServer::OnMessage, so the whole transition — intercept, gate,
    // LOAD_LEVEL broadcast — has already run by the time this returns.
    Level().Send(p, net_flags(TRUE));
    return true;
}

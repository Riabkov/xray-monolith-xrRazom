#include "stdafx.h"
#include "pch_script.h"
#include "xrr_net_manager.h"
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

// One-shot, armed only by a host level transition that has peers, consumed by
// the next on_alife_load. A transition is not a save load: the world is
// continuous and the sidecar about to be re-read was written from THIS PeerDb
// moments earlier, so re-reading it is a no-op by intent. In practice it is
// lossy — a peer only begins its leave-flush and m_data harvest when LOAD_LEVEL
// reaches it, so those reports land in the window between the autosave's
// sidecar write and this reload, and the reload drops them. Disarmed at the
// top of on_host_save_load (a deliberate save load always replaces PeerDb
// wholesale) and in end_session (an aborted transition must not latch into
// the next session's first load).
static bool s_peerdb_keep_live_on_next_load = false;

void XrrNetManager::disarm_peerdb_keep_live_on_next_load()
{
    s_peerdb_keep_live_on_next_load = false;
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
        // Mid-join, behind the load screen, the player has no agency and so no
        // transition intent — a changer contact here is the blind actor standing
        // in one. Dropped, not deferred: a queued request would fire a stale
        // group transition the moment the hold lifts. Stepping out and back in
        // after release re-triggers it normally.
        if (mgr->pending_world_sync())
        {
            Msg("! [xrRazom] PEER_LEVEL_REQUEST suppressed — load-screen hold active");
            return true;
        }
        mgr->send_peer_level_request(gvid, lvid, pos, angles);
        return true;
    }
    mgr->set_host_directed_level_change(false);

    // Readiness barrier: never pull the world out from under a peer that is
    // still loading into the current one. Refused, not queued — the host walks
    // into the changer again once the peer reports in. A scripted change_level_now
    // refused here is dropped, hence the loud line.
    xr_string waiting_nick;
    if (mgr->is_host() && mgr->is_session_active() && mgr->any_peer_in_flight(waiting_nick))
    {
        Msg("! [xrRazom] transition blocked — waiting for '%s' to finish loading",
            waiting_nick.c_str());
        mgr->queue_join_notice(waiting_nick.c_str(), "waiting", waiting_nick.c_str());
        return true;
    }

    // Co-op suppresses pause (CGamePersistent::CanBePaused), so a REMOTE-
    // initiated transition can land while a dialog is still shown here — the
    // level-changer confirm, inventory, etc. Vanilla never unloads with a live
    // dialog: teardown skips StopMenu, leaking the global UI cursor 'shown'
    // state into the next level (pointer stays visible until an inventory
    // open/close rebalances it). Restore the invariant: close shown dialogs
    // before the reload starts.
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
    if (!mgr || !mgr->has_pending_join()) return;
    if (!ai().get_alife()) return;

    CSE_ALifeDynamicObject* obj = ai().alife().objects().object(0, true);
    if (!obj) return;
    CSE_ALifeCreatureActor* actor = smart_cast<CSE_ALifeCreatureActor*>(obj);
    if (!actor) return;

    u32   gvid = mgr->pending_join_gvid();
    u32   lvid = mgr->pending_join_lvid();
    float x    = mgr->pending_join_x();
    float y    = mgr->pending_join_y();
    float z    = mgr->pending_join_z();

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
    // Host-authoritative health, delivered on LOAD_LEVEL. Seeding the CSE is the
    // engine's own mechanism and it wins the reinit race by construction:
    // CEntityAlive::net_Spawn calls conditions().reinit() FIRST, then
    // CEntity::net_Spawn does SetfHealth(E->get_health()). The peer therefore
    // comes online already at the right health, the same way an NPC comes online
    // with its configured loadout — no post-spawn write, no deferred re-apply.
    //
    // FLOORED ALIVE, always. A dead actor must never be handed to world-create:
    // it hangs the peer on the load screen, and CEntity::net_Spawn stamps
    // m_level_death_time on a <=0 spawn, which makes AlreadyDie() true so
    // shedule_Update's KillEntity never fires and the death sequence never runs
    // at all. A join-into-death is latched instead and executed by the kill seam
    // in update(), once the world is genuinely live.
    const float join_hp = mgr->pending_join_health();
    mgr->set_join_died(join_hp <= 0.f);
    actor->set_health(_max(join_hp, 0.01f));
    graph.reinitialize_level(ai().alife().objects());
    graph.add(actor, new_gvid);

    Msg("[xrRazom] Actor start level overridden: gvid=%u lvid=%u pos=(%.1f,%.1f,%.1f) hp=%.3f%s",
        gvid, lvid, x, y, z, actor->get_health(),
        mgr->join_died() ? " (joined dead — kill deferred to world-live)" : "");

    mgr->clear_pending_join();

    // The LOAD_LEVEL handler set host_directed_level_change to suppress
    // re-forwarding the peer's responding ChangeLevel. The pre-game / rejoin boot
    // places the actor by graph-move above instead of ChangeLevel, so the only
    // reset (in CALifeUpdateManager::change_level) never fires and the flag would
    // stay stuck true — making the peer's first real level-changer contact
    // transition locally instead of forwarding PEER_LEVEL_REQUEST to the host.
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

    // Capture the virgin frontier HERE — unconditionally, bundle or not. This
    // is the one instant the peer's generator holds exactly its bootstrap
    // allocation: Connect has loaded all.spawn, SLS_Default hasn't run, and the
    // gear injection below hasn't reserved a single host-band id yet. The
    // original capture site (world-ready) counted those adopted ids as the
    // peer's own allocation, so every session reported a frontier above the
    // last session's gear and the host's lease window shrank until the pool
    // starved.
    xrr::idspace::peer_capture_frontier("peer bootstrap (pre-gear)");

    // Ghost sweep — MUST stay inside this function, before the lease/seed/gear
    // below (they adopt into the ids it frees) and before SLS_Default: the
    // first online switch is the very next statement after this function
    // returns (SLS_Default → game_sv_Single::sls_default → update_switch), and
    // a sweep after it releases ONLINE ghosts, reopening the doomed-CObject
    // window this seam exists to close. Positive session gate: this function
    // also runs in SOLO, where a stale sweep would delete saveable world
    // objects and the next autosave would persist the loss.
    if (xrr_is_peer_session())
    {
        // Once per world entry, ahead of every adopt: close the previous
        // entry's adopt-fallback tally and re-arm the divergence alarm.
        // Unconditional — a DETACH-born world has no stash but is still a new
        // entry.
        xrr_adopt_fallback_new_entry();
        xrr_peer_apply_static_live_set();
    }

    // Reserve the LOAD_LEVEL-carried lease into THIS generator, before the gear
    // injection and before the first update. From here on every fresh mint
    // draws the pool, so nothing can land in the host's window — which is
    // exactly what the pool-less mints did while the lease still rode
    // CLIENT_READY. Unconditional, like the capture above: a transition with no
    // bundle still needs its pool.
    xrr::idspace::peer_apply_stashed_lease();

    // World seed AFTER the lease apply — see the twin seam in set_game_loaded
    // for the ordering rationale. Both seams idempotent, first one wins.
    xrr::worldseed::peer_apply_stashed_seed();

    if (!mgr->has_pending_restore()) return;
    mgr->pending_restore().inject_at_world_create();
}

void XrrNetManager::reset_level_state()
{
    // Mirror NPCs are not collected for deferred release: they spawn
    // flCanSave=FALSE (never serialized, so the cross-level autosave reload
    // resurrects none) and the engine's net_Stop/Unload destroys the live
    // CObjects for free.
    //
    // Two-phase mirror teardown: drop weapon/torch/prop tracking NOW — torch
    // detach + prop remove_child need the live level; the entities themselves
    // are the engine teardown's to destroy — but keep the
    // mirror + player-dummy id maps until the objects are actually destroyed.
    // Emptying them here un-gates
    // xrr_is_mirror_npc()/xrr_is_player_dummy() while the mirror CObjects are
    // still alive — every UpdateCL until destruction (frames during the
    // transition autosave + the Objects.Update pump inside net_Stop's
    // remove_objects) then runs the full vanilla brain on an AI that was never
    // driven, which CTDs (freed m_active_elems in CControl_Manager::
    // update_frame, slex dump 2026-07-13). Phase 2 = on_level_objects_removed(),
    // called from CLevel::net_Stop after remove_objects.
    m_mirrors.begin_level_teardown();
    clear_level_sync_state();
    clear_pending_restore();

    // Peer load-screen hold: re-arm closed for the level we're entering. The
    // cross-level branch in handle_load_level re-sets m_pending_world_sync after
    // this; the host's broadcast-settle fields are intentionally left untouched
    // (on_host_level_change manages them).
    m_pending_world_sync = false;
    m_join_bulk_received = false;
    m_join_complete      = false;   // peer must wait for the NEW level's JOIN_PRE_COMPLETE

    // Deferred CLIENT_READYs reference the OLD level's world — replaying them
    // after a transition/save-load would sync a peer against stale state.
    m_deferred_client_ready.clear();

    // Clear the TRANSITION_PENDING dedup latch. A peer sets it in
    // notify_transition_pending() but never consumes it (seam C is host-only);
    // clearing on every level reset keeps a stale peer latch from suppressing
    // the first seam C after a re-host.
    m_transition_notice_sent = false;
}

// ── Level teardown, phase 2 ──────────────────────────────────────────────────
// Bridge target for xrr_on_level_objects_removed(): CLevel::net_Stop calls it
// right after remove_objects() has destroyed every live CObject — only now is
// it safe to drop the mirror + player-dummy id maps that gate
// xrr_is_mirror_npc()/xrr_is_player_dummy() (see reset_level_state). Runs on
// EVERY net_Stop (transition, save load, quit to menu): with no objects left
// the registries must be empty regardless of which path tore the level down.
// clear() is idempotent, and its torch-detach/prop loops no-op here —
// begin_level_teardown already dropped the tracking, or the entities are gone
// and net_Find returns null. (Weapons are no longer released at teardown —
// the engine's own unload destroys them.)

void XrrNetManager::on_level_objects_removed()
{
    const size_t mirrors = m_mirrors.client_ids().size();
    const size_t dummies = m_dummies.client_ids().size();
    m_mirrors.clear();
    clear_player_dummy_maps();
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
// the current level. Broadcasts LOAD_LEVEL to every peer, collects stale proxy
// host IDs for post-load cleanup, and resets per-level broadcast state.

void XrrNetManager::on_host_level_change(u16 target_gvid, u32 target_lvid,
                                         const Fvector& target_pos,
                                         const Fvector& target_angles)
{
    // Consume the accept-time notice latch (seams A/B) for this transition,
    // whether or not we have peers — a stale latch must not survive into the
    // next transition's dedup check.
    const bool notice_already_sent = m_transition_notice_sent;
    m_transition_notice_sent = false;

    if (!m_is_host || m_players.peers().empty())
        return;

    // Resolve level name from game vertex.
    const CGameGraph::CVertex* gv = ai().game_graph().vertex(target_gvid);
    LPCSTR level_name = *ai().game_graph().header().level(gv->level_id()).name();

    Msg("[xrRazom] Host level change -> %s.  Broadcasting LOAD_LEVEL to %u peers.",
        level_name, (u32)m_players.peers().size());

    // ── Seam C: fade notice for host-initiated transitions with no earlier seam.
    // Direct change_level_now() and silent engine changers send M_CHANGE_LEVEL
    // without touching any Lua accept seam (A: _G.ChangeLevel wrap; A2: the
    // ui_sr_teleport OnMsgOk wrap covering manual map-edge accepts, which fire
    // 3s + autosave BEFORE the drop-waypoint teleport reaches the engine
    // changer), and being host-initiated they never produce a
    // PEER_LEVEL_REQUEST (seam B). This is the one host choke point they all
    // reach, so notify peers here when no earlier seam did. Peers fade +
    // input-lock; the visible fade lasts until their own LOAD_LEVEL reload
    // begins (bounded by the peer's own transition autosave). Skipped when
    // already notified (seams A/A2 latch at accept time; peer-initiated is
    // covered by seam B) so no double-send.
    if (!notice_already_sent)
    {
        Msg("[xrRazom] transition pending (seam C: host-initiated, no Lua wrap) "
            "-> notifying %u peers", (u32)m_players.peers().size());
        notify_transition_pending();
        // Our own send re-latched; clear it so the NEXT transition's dedup
        // starts clean (this transition is already being announced).
        m_transition_notice_sent = false;
    }

    // A same-level ChangeLevel (e.g. a debug PDA teleport the engine promotes
    // to a transition) re-spawns the peer's actor EMPTY.  A cross-level change
    // instead reloads the peer's autosave, so the actor comes back with its
    // inventory intact.  Ship the inventory bundle ONLY on a same-level change
    // — the peer applies it as an additive reconciliation.  Sending it
    // cross-level would race the engine's own inventory reload and could spawn
    // duplicates.
    const bool same_level =
        g_pGameLevel && (0 == xr_strcmp(level_name, Level().name().c_str()));

    // ── 1. Broadcast LOAD_LEVEL to each peer (heading-aware forward fan) ──────

    // A level changer drops the actor at target_pos facing target_angles, and
    // the reciprocal (return) changer always sits BEHIND that facing — you
    // emerged from it. The old blind ring could offset a peer in any direction,
    // including straight back through that return changer: its feel_touch then
    // forwarded a PEER_LEVEL_REQUEST and bounced the whole group mid-load (the
    // X-16 symptom). Offsetting peers FORWARD (deeper into the level) instead is
    // safe by construction. setHP(yaw,0) is the engine's own facing convention
    // (-sin,0,cos); `right` is its horizontal perpendicular for a lateral fan
    // that keeps multiple peers abreast without exact-stacking collision shove.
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
            // Keep last_pos in sync with last_level: the autosave fired by
            // change_level() runs before peer can send PLAYER_STATE from the
            // new level, so without this the sidecar pairs the new level
            // with stale old-level coords -> peer reloads under the map. Store
            // the peer's actual (fanned) arrival, not the raw target.
            pd->last_pos   = peer_pos;
        }

        // Same-level -> actor respawns empty, send the bundle for refill.
        // Cross-level -> engine restores inventory; skip to avoid duplication.
        //
        // Unlike the save-load path this one needs no deferral: the world it
        // reloads is the autosave written by change_level() a moment from now,
        // i.e. AFTER these ids are reserved — and a bare reservation holds the id
        // against every other minter while being flCanSave=FALSE, so that
        // autosave cannot contain it. (Only same_level passes `pd` at all, so a
        // cross-level transition mints nothing here.)
        // health rides even on the cross-level arm, which passes no bundle: the
        // peer's world-create seed would otherwise fall back to full HP and heal
        // it on every transition.
        // with_seed follows the same autosave-persistence split as the bundle:
        // cross-level, the peer's ChangeLevel autosave carries every seed entry
        // (all flCanSave by construction), so re-sending applies nothing;
        // same-level is a disconnect + fresh rebuild and needs the full set.
        send_load_level(peer.netid, level_name, target_lvid, target_gvid,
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
    // initial join). Close the gate now; set_game_loaded re-arms the deadline.
    m_host_post_transition  = true;
    m_level_change_in_flight = true;   // drop further changer requests until live
    m_broadcast_resume_at   = 0;
    // The peers we just told to transition are about to report their final
    // state; keep the live PeerDb across the world reload so it survives.
    s_peerdb_keep_live_on_next_load = true;

    Msg("[xrRazom] Host level change: broadcast done, state reset for %s.", level_name);
}

// ── Host in-game save load ──────────────────────────────────────────────────
// Engine bridge: readiness barrier in front of the save-load seam below
// (M_LOAD_GAME / M_RELOAD_GAME — menu dialog, quickload, death-screen load, and
// a peer's delegated death-screen load, which funnels through the same seam).
// Returns false with no side effect outside a live host session, so the
// baseline single-player path is unchanged.

bool xrr_block_host_save_load()
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host() || !mgr->is_session_active())
        return false;

    xr_string waiting_nick;
    if (!mgr->any_peer_in_flight(waiting_nick))
        return false;

    Msg("! [xrRazom] save load blocked — waiting for '%s' to finish loading",
        waiting_nick.c_str());
    mgr->queue_join_notice(waiting_nick.c_str(), "waiting", waiting_nick.c_str());
    return true;
}

// Called from Level_network_messages.cpp before M_LOAD_GAME / M_RELOAD_GAME
// processing. Loads the target save's .xrr_peers sidecar, sends LOAD_LEVEL
// (with inventory) to peers that exist in the sidecar, sends SESSION_RESET
// (reason=1) to peers without data, and resets all level-specific state.
// Exception: a connected peer that has never created a character (still on the
// faction/loadout screen) is kept — its PEER_CHARACTER_SELECT arrives later and
// is handled against the loaded save's world, so the join flow just resumes.

void XrrNetManager::on_host_save_load(pcstr save_name)
{
    if (!m_is_host)
        return;

    if (!save_name || !save_name[0])
        return;

    // A deliberate save load always replaces PeerDb wholesale — a flag left
    // armed by an in-flight level transition must not skip this load's reread.
    disarm_peerdb_keep_live_on_next_load();

    // Before any early return below: a previous save-load that never reached the
    // alife-load seam must not replay its placement into this world.
    m_pending_save_load_notify.clear();

    if (m_players.peers().empty())
    {
        // Hosting with nobody connected, but the world is switching saves —
        // PeerDb and the per-level registries must follow it anyway. Without
        // this, load A (with sidecar) → load B (without: clears PeerDb) →
        // load A again left PeerDb empty, so the next joiner failed
        // HasPeerData and was mis-routed to the faction screen; stale
        // level registries (destroyed ids etc.) from the previous world would
        // likewise leak into the next joiner's join bulk.
        reset_level_state();
        XrrPdaSync::on_world_reload();   // spot ids die with the world (join-bulk leak otherwise)
        xrr_released_statics_clear();    // tombstones die with it too (stale join replay otherwise)
        on_alife_load(save_name, /*loaded_from_save=*/true);
        Msg("[xrRazom] on_host_save_load: no peers — PeerDb refreshed from '%s' (%s)",
            save_name, m_peer_db.empty() ? "no sidecar/empty" : "entries loaded");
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

    // Anchor gvid/lvid + fallback spawn pos on the ACTOR's saved location —
    // that is exactly where the host loads in, so a peer without a usable
    // saved position lands next to the host. (Scanning for just any vertex on
    // the level can pick a point outside the playable area, past the map-edge
    // restrictors.) The wrapper's actor fields come from the same parse that
    // produced level_name, so they're valid whenever level_name resolved.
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
        (u32)m_players.peers().size(), save_db.empty() ? "empty" : "present");

    // ── 3. Notify each peer (deferred to the alife-load seam, see below) ─────

    int peer_idx = 0;

    for (const auto& peer : m_players.peers())
    {
        xr_string nick = m_players.peer_nickname(peer.netid);
        PeerPlayerData* pd = save_db.find(nick.c_str());

        if (pd)
        {
            pcstr faction = pd->faction.empty() ? "" : pd->faction.c_str();

            // Use the peer's saved position only when it was captured on the
            // level this save loads into. Sidecar entries carry over across
            // re-saves for peers not connected at save time, so last_pos can
            // belong to a different level entirely — those coords would strand
            // the peer at a nonsense spot (the join/manual-transition paths
            // already guard on last_level; this path must too).
            const bool saved_pos_valid = pd->last_level == level_name
                                      && pd->last_pos.magnitude() > 0.1f;
            Fvector spawn_pos = saved_pos_valid ? pd->last_pos : fallback_pos;
            if (!saved_pos_valid)
                Msg("[xrRazom] on_host_save_load: '%s' saved pos unusable (last_level='%s', loading '%s') — spawning at host save position",
                    nick.c_str(), pd->last_level.c_str(), level_name);

            // Slight XZ spread for multiple peers, kept tight (0.5 m) so a peer
            // whose saved spot sits near a level changer isn't pushed across its
            // boundary -> mid-load bounce. A save reload has no changer arrival
            // heading (unlike on_host_level_change's forward fan), and last_pos
            // is where the peer actually stood, so a small ring suffices here.
            const float angle = peer_idx * 2.09f;
            spawn_pos.x += std::cos(angle) * 0.5f;
            spawn_pos.z += std::sin(angle) * 0.5f;

            // Two LOAD_LEVELs. This one carries NO bundle — its job is only to
            // fire handle_load_level's fresh_rejoin (DETACH kind) so the peer
            // disconnects and rebuilds immediately instead of continuing to
            // play in a world we've already discarded while our load runs.
            //
            // The bundle is deferred to the alife-load seam: send_load_level
            // mints gear ids from the generator of the world we're leaving,
            // but the target save re-claims some of those same ids on load,
            // so XrrPendingRestore applies the bundle once the target world is
            // current (the peer sits behind its load screen the whole time —
            // xrr_should_hold_load — so no window exists to miss it).
            //
            // Health still travels on this bundle-less send: the DETACH is
            // what seeds the peer's world, so this is what net_start2 reads.
            send_load_level(peer.netid, level_name, best_lvid, best_gvid,
                            spawn_pos.x, spawn_pos.y, spawn_pos.z,
                            faction, /*with_seed=*/false,
                            /*pd=*/nullptr, XRR_LOAD_SAVE_LOAD_DETACH,
                            pd->health);

            PendingSaveLoadNotify n;
            n.netid      = peer.netid;
            n.nick       = nick;
            n.level_name = level_name;
            n.faction    = faction;
            n.lvid       = best_lvid;
            n.gvid       = best_gvid;
            n.pos        = spawn_pos;
            m_pending_save_load_notify.push_back(std::move(n));
            ++peer_idx;

            Msg("[xrRazom] on_host_save_load: detach LOAD_LEVEL sent to '%s' (netid=%llu) — "
                "%u-item bundle deferred to the alife-load seam",
                nick.c_str(), peer.netid, (u32)pd->inventory.size());
        }
        else
        {
            // Pending joiner: connected but never in-game (has_character only
            // flips in handle_peer_character_select / handle_client_ready).
            // Keep the connection — there is no proxy, ready state, or sidecar
            // entry to reconcile, and the faction screen's eventual
            // PEER_CHARACTER_SELECT is built from the host's live position at
            // handling time, i.e. the loaded save's world.
            // (m_peer_db is still the pre-reload session db here; the entry was
            // created by HELLO's ensure().)
            const PeerPlayerData* cur = m_peer_db.find(nick.c_str());
            if (cur && !cur->has_character)
            {
                Msg("[xrRazom] on_host_save_load: keeping pending peer '%s' (netid=%llu) — no character yet",
                    nick.c_str(), peer.netid);
                continue;
            }

            // No sidecar data for this peer — disconnect with reason.
            XrrWriter w;
            w.w_u8(1);  // reason: no peer data in loaded save
            send_rpc_to(peer.netid, XrrMsgType::SESSION_RESET, w.buf);

            Msg("[xrRazom] on_host_save_load: SESSION_RESET (no data) sent to '%s' (netid=%llu)",
                nick.c_str(), peer.netid);
        }
    }

    // Proxies need no deferred release: they spawn flCanSave=FALSE (never
    // serialized — the loaded save contains none) and the load's net_Stop/Unload
    // frees the live CObjects. Fresh proxies spawn on peer CLIENT_READY.

    // ── 4. Clear level-specific tracking state ───────────────────────────────

    reset_level_state();

    // Spot-sync bookkeeping is keyed on alife ids of the world being discarded;
    // clear_level_sync_state deliberately skips it (spots span level transitions
    // within one world), but a save load replaces the world. Left stale, the
    // old world's entries ride the re-run join bulk (step 5 → CLIENT_READY →
    // append_*_to_join_bulk) and attach to arbitrary objects in the new world.
    // The loaded world's own spots repopulate through the Lua add seam.
    XrrPdaSync::on_world_reload();

    // Same reasoning for the released-statics tombstones: a release recorded in
    // the discarded timeline is not a fact in the loaded world — a save taken
    // before the release still HAS the object, and the join replay would kill
    // the peer's correctly-seeded copy (the section fingerprint matches: it is
    // the same object). Transitions keep the list — their timeline is
    // continuous, so tombstones stay valid.
    xrr_released_statics_clear();

    // ── 5. Allow sync_join_all to re-run on CLIENT_READY after reload ────────

    for (const auto& peer : m_players.peers())
        m_players.clear_ready(peer.netid);

    // ── 6. Reset broadcast state ─────────────────────────────────────────────
    // Don't set m_game_loaded = false: same-level QuickLoad won't fire
    // actor_on_first_update, so the flag would stay false forever — gating
    // dispatch_pending and blocking CLIENT_READY from reconnecting peers.
    // Cross-level MakeReconnect calls set_game_loaded(true) from
    // actor_on_first_update; calling it here is idempotent.

    m_ai_broadcast.reset();
    m_phys_broadcast.reset();
    m_corpse_broadcast.reset();
    xrr_player_sync_reset();
    m_broadcast_resume_at = 0;   // drop any stale post-transition settle deadline
    set_game_loaded(true);   // keeps dispatch gate open

    // ── 7. Reload PeerDb from sidecar, preserving live connection state ──────
    // Canonical world-reload (re-run by the xrr_on_alife_load seam once the
    // engine finishes loading — idempotent: same sidecar, same rebind).

    on_alife_load(save_name, /*loaded_from_save=*/true);

    Msg("[xrRazom] on_host_save_load: state reset complete for save '%s'.", save_name);
}

// ── PeerDb world seam ────────────────────────────────────────────────────────
// THE single PeerDb (re)load point: called from CALifeUpdateManager::load via
// the xrr_on_alife_load bridge for every world creation (save load or new
// game), and from on_host_save_load step 7 above. The .xrr_peers sidecar is
// the single source of truth: PeerDb always mirrors the world, is mutated on
// disk only at save creation (xrr_on_alife_save), and is never touched by
// session start/end.

void XrrNetManager::on_alife_load(pcstr game_name, bool loaded_from_save)
{
    const bool keep_live = s_peerdb_keep_live_on_next_load;
    s_peerdb_keep_live_on_next_load = false;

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
        m_peer_db.clear();
        if (loaded_from_save && game_name && game_name[0])
            m_peer_db.load(game_name);
    }

    // Re-bind live connections to their sidecar entries. Peers without an
    // entry (pending joiners, SESSION_RESET targets) simply don't match —
    // sidecars only carry has_character peers. No-op in solo / on peers.
    for (const auto& peer : m_players.peers())
    {
        xr_string nick = m_players.peer_nickname(peer.netid);
        if (PeerPlayerData* pd = m_peer_db.find(nick.c_str()))
        {
            pd->netid     = peer.netid;
            pd->connected = true;
        }
    }
}

// ── Deferred save-load notify (the second half of on_host_save_load) ─────────
// Runs from the xrr_on_alife_load seam, AFTER on_alife_load() has re-read the
// target save's sidecar into m_peer_db — so the PeerPlayerData found here is the
// same entry on_host_save_load looked at, and the ids minted for its bundle come
// from the generator of the world that is now actually loaded.

bool XrrNetManager::save_load_notify_pending(u64 netid) const
{
    for (const PendingSaveLoadNotify& n : m_pending_save_load_notify)
        if (n.netid == netid) return true;
    return false;
}

void XrrNetManager::flush_pending_save_load_notify()
{
    if (m_pending_save_load_notify.empty()) return;

    // Take the list first: a failure part-way must not leave a half-drained
    // queue behind for the next world to replay.
    xr_vector<PendingSaveLoadNotify> pending;
    pending.swap(m_pending_save_load_notify);

    for (const PendingSaveLoadNotify& n : pending)
    {
        PeerPlayerData* pd = m_peer_db.find(n.nick.c_str());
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
        send_load_level(n.netid, n.level_name.c_str(), n.lvid, n.gvid,
                        n.pos.x, n.pos.y, n.pos.z,
                        n.faction.c_str(), /*with_seed=*/true, pd,
                        XRR_LOAD_SAVE_LOAD, pd->health);

        Msg("[xrRazom] save-load notify: LOAD_LEVEL sent to '%s' (netid=%llu) with %u inv items "
            "— minted against the LOADED world", n.nick.c_str(), n.netid,
            (u32)pd->inventory.size());
    }
}

// ── Peer-initiated level transition ─────────────────────────────────────────
// Peer → host: forward level-changer target to the host so it can initiate
// a group transition via the normal on_host_level_change path.

void XrrNetManager::send_peer_level_request(u16 gvid, u32 lvid,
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
    send_to_host_reliable(XrrMsgType::PEER_LEVEL_REQUEST, w.buf);

    const CGameGraph::CVertex* gv = ai().game_graph().vertex(gvid);
    LPCSTR level_name = *ai().game_graph().header().level(gv->level_id()).name();
    Msg("[xrRazom] Sent PEER_LEVEL_REQUEST to host: level=%s gvid=%u lvid=%u",
        level_name, (u32)gvid, lvid);
}

// Host-side: inject M_CHANGE_LEVEL into the local engine pipeline so the
// existing on_host_level_change hook fires naturally.

bool XrrNetManager::handle_peer_level_request(u16 gvid, u32 lvid,
                                               const Fvector& pos, const Fvector& angles,
                                               HSteamNetConnection requester)
{
    if (!m_is_host) return false;

    // A change is already injected and not yet live — drop extra changer
    // requests until it completes. Catches a second peer hitting the same
    // changer in the same dispatch batch (before on_host_level_change flips
    // the gate). A request that instead sat in the queue THROUGH the load is
    // dropped earlier by the queue purge in set_game_loaded. One transition
    // per changer contact.
    if (m_level_change_in_flight)
    {
        Msg("[xrRazom] PEER_LEVEL_REQUEST: level change already in flight — dropped");
        return false;
    }

    // Same readiness barrier the host's own changer contact hits in
    // xrr_intercept_level_change; the requester is the only one who needs to
    // hear about it, so the refusal goes to its screen alone.
    xr_string waiting_nick;
    if (any_peer_in_flight(waiting_nick))
    {
        Msg("! [xrRazom] PEER_LEVEL_REQUEST: transition blocked — waiting for '%s' to finish loading",
            waiting_nick.c_str());
        const u64 requester_netid = m_players.netid_by_conn(requester);
        if (requester_netid)
            rpc_peer_screen_msg(requester_netid, 2, waiting_nick.c_str());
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
    Level().Send(p, net_flags(TRUE));

    // Close the in-flight gate now — on_host_level_change won't run until the
    // engine processes this M_CHANGE_LEVEL next frame, so a second request in
    // this same dispatch batch would otherwise inject a duplicate transition.
    m_level_change_in_flight = true;
    return true;
}

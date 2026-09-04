#include "stdafx.h"
#include "pch_script.h"
#include "xrr_mirror_registry.h"
#include "xrr_mirror_apply.h"   // xrr_erase_monster_ability_state
#include "../net/xrr_net_manager.h"
#include "../sync/xrr_alife_send.h"   // ENTITY_RELEASED send
#include "../core/xrr_engine_bridge.h"
#include "../core/xrr_perf_stats.h"   // crow_forced / sched_bubble counters
#include "../core/xrr_id_space.h"     // host_reserve_lease_records_after_load (Wave 1)
#include "../sync/xrr_possession.h"   // xrr_forget_gear_reservations (Wave 2 Stage 1)
#include "../ai/xrr_ai_broadcast.h"   // alive-NPC registry — crow-set population
#include "../player/xrr_peer_proxy.h" // proxy relation snapshot + host wire-id drop
#include "../net/xrr_net_level_change.h"  // PeerDb world seam + save-load notify flush
#include "../net/xrr_world_entry.h"       // the load-screen hold latch
#include "xrr_mirror_lean.h"
#include "../sync/xrr_entity_release.h"
#include "Level.h"                          // Level().Objects — resolve_obj / crow-set rebuild
#include "../../xrEngine/xr_object_list.h"  // net_Find — crow-set rebuild
#include "../../xrEngine/vis_common.h"      // vis_data::hom_frame — peer render-visibility
#include "ai_space.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "Actor.h"               // Actor() — target of mirror→actor goodwill
#include "relation_registry.h"   // RELATION_REGISTRY().SetGoodwill (mirror crosshair colour)

// ── Mirror registry ──────────────────────────────────────────────────────────
// Authoritative registration / lookup for peer-side mirror NPCs and player
// dummies. xrr_is_mirror_npc() is the canonical check used in engine hooks
// (shedule_Update, UpdateCL) to suppress AI and enable the sync path for peer
// mirror entities. We deliberately do NOT use Local()/Remote() flags — those
// gate dormant vanilla MP paths (net_Export R_ASSERT, net_Relevant,
// MakeUpdatePackets) that must not activate in Anomaly's single-player context.
//
// Subsystems split across sibling .cpps:
//   xrr_mirror_weapon.cpp   — refill/release/ensure + slot activation drain
//   xrr_mirror_torch.cpp    — torch spawn/release + apply/drain
//   xrr_mirror_detector.cpp — detector mesh + arm pose
//   xrr_mirror_spawn.cpp    — pending mirror spawn/setup + peer grenade drain
//
// Peer/host hit RPC senders and host-side relay live in
// net/xrr_rpc_npc_hit.cpp alongside the receive-side handlers.

bool MirrorRegistry::is_mirror(u16 id) const
{
    return m_client_ids.count(id) != 0;
}

bool MirrorRegistry::is_corpse(u16 id) const
{
    return m_corpse_ids.count(id) != 0;
}

// `id` is the id the entity actually came up at. Under adoption that IS the
// host's id; if the adopt fell back it is not, and registering the real one is
// what keeps xrr_is_mirror_npc() true for the live CObject (an un-gated mirror
// runs the vanilla brain and crashes). The host-keyed channels then simply miss
// it — the degradation stage 4 accepted, with xrr_adopt_host_id's fallback
// counter as the detector.
void MirrorRegistry::add(u16 id)
{
    m_client_ids.insert(id);
}

CObject* MirrorRegistry::resolve_obj(u16 id) const
{
    if (!g_pGameLevel || !is_mirror_or_corpse(id)) return nullptr;
    return Level().Objects.net_Find(id);
}

void MirrorRegistry::remove_client(u16 client_id)
{
    // Capture the weapon/torch entity ids BEFORE releasing them. release_weapon
    // and release_torch GE_DESTROY these items (and erase their tracking maps),
    // but the child loop below iterates se->children — which STILL lists them
    // this tick, because GE_DESTROY is async and the CSE child list isn't pruned
    // until the event processes. Re-releasing the same id queues a SECOND
    // GE_DESTROY: the engine frees the CSE/id twice, orphaning the live CObject
    // and recycling its id under it — surfacing as "entity not found" reject spam
    // and a dangling ph_ref_object crash in the MT-thread physics collision step.
    // So skip them in the loop; they are already torn down exactly once above.
    const auto wit = m_weapons.find(client_id);
    const u16  weapon_item = (wit != m_weapons.end()) ? wit->second.item_id : u16(-1);
    const auto tit = m_torches.find(client_id);
    const u16  torch_item  = (tit != m_torches.end()) ? tit->second.item_id : u16(-1);

    release_weapon(client_id);
    release_torch(client_id);
    release_prop(client_id);

    const CALifeSimulator* ca = ai().get_alife();
    if (ca)
    {
        CSE_Abstract* se = ca->objects().object(client_id, true);
        if (se)
        {
            // The NPC itself is NOT destroyed here (it survives as a corpse on
            // death; the ENTITY_RELEASED caller GE_DESTROYs it). xrr_release_entity
            // sends GE_DESTROY for online children — each is detached from the
            // parent's children list cleanly, so a later parent cascade finds no
            // stale entries. (Was: raw release orphaned the live child CObjects +
            // recycled their ids, and produced "entity not found" reject spam.)
            // Copy: the release path mutates se->children in-place.
            const xr_vector<u16> children_copy = se->children;
            for (u16 child_id : children_copy)
            {
                if (child_id == weapon_item || child_id == torch_item)
                    continue;   // already GE_DESTROYed by release_weapon/release_torch
                xrr_release_entity(child_id);
            }
        }
    }

    xrr_invalidate_mirror_lean(client_id);
    cancel_pending_arm(client_id);

    m_client_ids.erase(client_id);
    m_corpse_ids.erase(client_id);
    m_actor_goodwill.erase(client_id);
    m_last_flags.erase(client_id);
    m_last_body_state.erase(client_id);
    m_last_mental_state.erase(client_id);
    xrr_erase_monster_ability_state(client_id);
}

void MirrorRegistry::remove(u16 id)
{
    if (is_mirror_or_corpse(id))
        remove_client(id);
}

void MirrorRegistry::forget_attachments(u16 client_id)
{
    // The torch is a real a-life child and flCanSave=TRUE, so add_offline_impl keeps
    // it and add_online_impl brings it back at the same id. Forgetting it would let
    // the next AI_TORCH beat mint a second, untracked one. Only the attachment link
    // goes, or CAttachmentOwner::net_Destroy R_ASSERTs on the way out.
    detach_torch_attachment(client_id);
    m_props.erase(client_id);
    m_detector_sections.erase(client_id);
}

void MirrorRegistry::sample_stats() const
{
    XrrPerfStats& s = xrr_stats();
    s.mirrors_tracked = static_cast<u32>(m_client_ids.size() + m_corpse_ids.size());
    s.mirrors_live    = 0;
    if (!g_pGameLevel) return;
    for (u16 id : m_client_ids)
        if (Level().Objects.net_Find(id))
            ++s.mirrors_live;
    for (u16 id : m_corpse_ids)
        if (Level().Objects.net_Find(id))
            ++s.mirrors_live;
}

void MirrorRegistry::move_to_dead(u16 client_id)
{
    if (!is_mirror(client_id))
        return;   // not a live mirror — leave any existing corpse entry intact

    // The mirror becomes a corpse — do NOT wipe its inventory here. The corpse keeps
    // its items and the set reconcile (CONTAINER_SNAPSHOT kind=Corpse, which the host defers
    // until the dropped weapon has physically left the NPC) is authoritative for
    // corpse loot: it keeps matched items, spawns host-only loot, and releases surplus
    // — including the active weapon the host dropped to the world via ITEM_SPAWN.
    // The peer generates no loot of its own (death_manager NOP'd in xrr_patch_client),
    // and a dead NPC has no brain so CStalkerActionDead never runs to drop a duplicate
    // weapon locally. The old wipe (release_weapon + the full child loop in remove())
    // was an early-dev leftover: it double-freed the weapon/torch and forced reconcile
    // to respawn the entire corpse (kept=0 spawned=N).
    //
    // Torch/prop are visual lifecycles, not loot — release them. The torch must
    // enable(false) to detach cleanly from the parent attachment owner, otherwise
    // CAttachmentOwner::net_Destroy R_ASSERTs on level unload.
    release_torch(client_id);
    release_prop(client_id);

    // Forget the live weapon tracking WITHOUT destroying the weapon: it stays on the
    // corpse for reconcile to own, and this makes the ITEM_SPAWN-side
    // release_weapon a no-op so the weapon is released exactly once (by reconcile).
    m_weapons.erase(client_id);

    // Stop treating it as a LIVE mirror: AI-state deltas no longer apply, and
    // xrr_on_entity_die must see is_mirror()==false during Die() so it doesn't misreport
    // the peer as the killer. The id stays ours in the corpse set, so corpse container
    // sync keeps resolving it (is_mirror_or_corpse).
    xrr_invalidate_mirror_lean(client_id);
    m_client_ids.erase(client_id);
    m_last_flags.erase(client_id);
    m_last_body_state.erase(client_id);
    m_last_mental_state.erase(client_id);
    xrr_erase_monster_ability_state(client_id);

    m_corpse_ids.insert(client_id);
}

void MirrorRegistry::begin_level_teardown()
{
    // Wave 6 stage 2: tracked weapons are no longer destroyed here — tracking
    // is dropped and teardown is left to the engine (xrServer::Perform_destroy
    // tears down parent-last, the ordinary unload path). Safe because the
    // peer-side can_save() fix (xrServer_Objects_ALife_Monsters.h) now excludes
    // the whole avatar subtree from a transition autosave.
    m_weapons.clear();

    // Torches keep exactly one teardown obligation: the CAttachableItem detach,
    // or the parent stalker's CAttachmentOwner::net_Destroy hits a release-build
    // R_ASSERT(attached_objects().empty()) on unload. Detach only — the destroy
    // is the engine's, same as weapons above.
    for (const auto& kv : m_torches)
        detach_torch_attachment(kv.first);
    m_torches.clear();

    // Props are pure-visual script attachments — release_prop destroys no
    // entity (remove_child only), so it stays.
    {
        xr_vector<u16> clients;
        clients.reserve(m_props.size());
        for (const auto& kv : m_props)
            clients.push_back(kv.first);
        for (u16 cid : clients)
            release_prop(cid);
    }

    // NPC entity + children release is NOT done here — these entities may be
    // online (active CObjects), and releasing them mid-frame crashes the engine.
    // No explicit release is needed: mirror NPCs spawn flCanSave=FALSE (never
    // serialized, so the autosave reload resurrects none) and the engine's
    // net_Stop/Unload destroys the live CObjects for free on quit/transition.

    // Drop the deferred-action queues so no new mirror spawns/setups/equips
    // materialize between now and object destruction.
    m_pending_slot_activations.clear();
    m_pending_weapon_changes.clear();
    m_pending_torch_switches.clear();
    m_pending_spawns.clear();
    m_pending_setups.clear();
    m_pending_grenades.clear();
    m_deferred_equipped.clear();

    // The mirror set is intentionally KEPT (see header comment): live mirror
    // CObjects must stay xrr_is_mirror_npc()==true until remove_objects destroys
    // them, or their un-gated vanilla UpdateCL brain crashes during teardown.
}

void MirrorRegistry::clear()
{
    begin_level_teardown();

    for (u16 cid : m_client_ids)
        xrr_invalidate_mirror_lean(cid);

    m_client_ids.clear();
    m_corpse_ids.clear();
    m_last_flags.clear();
    m_last_body_state.clear();
    m_last_mental_state.clear();
    xrr_clear_monster_ability_state();
    m_weapons.clear();
    m_detector_sections.clear();
    m_torches.clear();
    m_props.clear();
    m_actor_goodwill.clear();
    // (pending queues already dropped by begin_level_teardown above)
}

// ── Mirror→actor relation ────────────────────────────────────────────────────
// Apply the host-authoritative goodwill onto the local relation registry as
// mirror→actor. SetGoodwill (not Change) — the host sends the absolute value, so a
// replay is idempotent. No-op until the actor exists (early join frames).
static void apply_mirror_goodwill_toward_actor(u16 client_id, s32 goodwill)
{
    CActor* actor = Actor();
    if (!actor) return;
    RELATION_REGISTRY().SetGoodwill(client_id, actor->ID(), goodwill);
}

void MirrorRegistry::set_actor_goodwill(u16 id, s32 goodwill)
{
    m_actor_goodwill[id] = goodwill;   // hold for a not-yet-online mirror
    if (is_mirror_or_corpse(id))
        apply_mirror_goodwill_toward_actor(id, goodwill);
}

void MirrorRegistry::apply_actor_goodwill(u16 client_id)
{
    auto it = m_actor_goodwill.find(client_id);
    if (it != m_actor_goodwill.end())
        apply_mirror_goodwill_toward_actor(client_id, it->second);
}

// Bridge function — called from vanilla engine files (CustomMonster.cpp, ai_stalker.cpp).
// Kept out of xrr_net_manager.h so engine files include only xrr_engine_bridge.h.
bool xrr_is_mirror_npc(u16 id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    return mgr && mgr->mirrors().is_mirror(id);
}

bool xrr_is_player_dummy(u16 id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    return mgr && mgr->dummies().is_dummy_local(id);
}

bool xrr_is_mirror_or_corpse(u16 id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    return mgr && mgr->mirrors().is_mirror_or_corpse(id);
}

void xrr_on_level_objects_removed()
{
    if (XrrNetManager* mgr = XrrNetManager::get())
        mgr->on_level_objects_removed();
}

// A peer-side mirror that has died (move_to_dead moved it out of the live set and
// into the corpse set). Used by CAI_Stalker::Hit / CBaseMonster::Hit to relay a
// peer's shot on a CORPSE to the host (which shoves the authoritative ragdoll;
// CORPSE_POSE streams the reaction back). Distinct from xrr_is_mirror_npc, which is
// false for corpses. No-op (false) outside an active session, so vanilla is untouched.
bool xrr_is_mirror_corpse(u16 id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active()) return false;
    return mgr->mirrors().is_corpse(id);
}

bool xrr_friendly_fire()
{
    XrrNetManager* mgr = XrrNetManager::get();
    return mgr && mgr->friendly_fire();
}

bool xrr_is_host()
{
    XrrNetManager* mgr = XrrNetManager::get();
    return !mgr || mgr->is_host();
}

bool xrr_is_peer_session()
{
    XrrNetManager* mgr = XrrNetManager::get();
    return mgr && mgr->is_session_active() && !mgr->is_host();
}

// ── Client-side alife-spawn gate ─────────────────────────────────────────────
// Backs the gated create/register bindings in alife_simulator_script.cpp.
// Armed from xrr_patch_client.apply (Lua), bypassed for the workshop's scoped
// craft window. Inert outside a peer session, so a stale armed flag from an
// earlier session (VM restarts don't reset DLL statics) cannot affect solo or
// host play.
static bool s_client_create_gate   = false;
static bool s_client_create_bypass = false;

void xrr_set_client_alife_create_gate(bool armed)
{
    s_client_create_gate   = armed;
    s_client_create_bypass = false;
}

void xrr_set_client_alife_create_bypass(bool allow)
{
    s_client_create_bypass = allow;
}

bool xrr_client_alife_create_blocked(const char* what)
{
    if (!s_client_create_gate || s_client_create_bypass) return false;
    if (!xrr_is_peer_session())                          return false;
    Msg("!XRR: alife():%s blocked on client", what ? what : "create");
    return true;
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

u32 xrr_player_dummy_ids(u16* out, u32 cap)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr) return 0;
    u32 n = 0;
    for (u32 host_id : mgr->dummies().host_ids())
    {
        if (n >= cap) break;
        out[n++] = u16(host_id);
    }
    return n;
}

void xrr_mirror_forget(u16 local_id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr) return;
    if (mgr->mirrors().is_mirror(local_id))
        mgr->mirrors().remove(local_id);
}

void xrr_send_entity_released(u16 host_id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (mgr && mgr->is_session_active() && mgr->is_host())
        xrr_alife_send_entity_released(mgr, host_id);
}

void xrr_tick(lua_State* L)
{
    if (XrrNetManager* mgr = XrrNetManager::get())
        mgr->update(L);
}

void xrr_menu_tick()
{
    // tick() resolves the Lua state itself — the menu has no actor to hand one in.
    if (XrrNetManager* mgr = XrrNetManager::get())
        mgr->tick();
}

void xrr_on_local_actor_net_spawned()
{
    if (XrrNetManager* mgr = XrrNetManager::get())
        mgr->on_local_actor_net_spawned();
}

void xrr_on_alife_save(const char* save_name)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr) return;
    // Refresh live proxies' reputation/rank/goodwill into PeerDb so this save
    // persists current values, not the stale snapshot from the last peer
    // disconnect. Both calls no-op when not hosting / no peers connected.
    xrr_proxy_snapshot_all_relations(mgr);
    mgr->peer_db().save(save_name);
}

void xrr_on_alife_load(const char* game_name, bool loaded_from_save)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr) return;
    // Wave 1: the generator was just rebuilt from the save — re-take the
    // leased ids in it, exactly like the gear ids below. Skipping this lets
    // the reloaded world's first mints reuse the freed band while the peer's
    // pool reservation still names those ids.
    if (mgr->is_host() && mgr->is_session_active())
    {
        xrr::idspace::host_reserve_lease_records_after_load();
        xrr::idspace::host_reset_static_watermark();   // describes the world that just died
        // Wave 2 Stage 1: same reasoning, same hazard — gear reservations are
        // generator marks with no entity behind them, so a rebuilt generator
        // has no record of them. Freeing them into it corrupts the block free
        // lists (vfFreeID is unchecked in release). Forget, never free.
        xrr_forget_gear_reservations();
        // Wave 5 stage 3: the host-actor stand-in is a generator reservation
        // with no entity behind it, exactly like a gear id — the rebuilt
        // generator has no record of it. Forget it here and let the next join
        // mint a fresh one; a host save-load forces a peer rejoin anyway.
        xrr_proxy_drop_host_actor_wire_id("alife load");
        // …and re-take them immediately. The generator now holds exactly the
        // ids the save carried and nothing else has minted from it yet, so this
        // is both the earliest and the only collision-free instant to do it.
        // Forget MUST precede this: the two halves live in different generator
        // instances and freeing across that boundary corrupts the heap.
        xrr_reserve_gear_ids_at_alife_load();
    }
    // Wave 1: frontier lineage — only a FRESH new game resets the peer's
    // bootstrap-frontier capture; save reloads keep it (§3.3.4 ratchet fix).
    xrr::idspace::peer_on_world_created(loaded_from_save);
    // Sidecar = single source of truth: PeerDb always mirrors the world that
    // was just created. See xrr_level_on_alife_load / bridge contract.
    xrr_level_on_alife_load(mgr, game_name, loaded_from_save);

    // …and only NOW can a save-load's LOAD_LEVEL go out: its gear bundle is
    // minted as it is written, from THIS world's generator, so the ids it hands
    // the peer cannot be ones the loaded save already owns. PeerDb was just
    // re-read from that save's sidecar above, which is the data the bundle is
    // built from.
    if (mgr->is_host())
        xrr_level_flush_save_load_notify(mgr);
}

// Peer-side hard invariant for the alife switch-online path (Stage E of the NPC
// lifecycle rework). See xrr_engine_bridge.h for the full contract. Block the
// peer's own native creatures/squads from going online; allow host-driven mirrors
// and player-dummy proxies; no-op on host / solo.
bool xrr_peer_blocks_online(u16 id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active() || mgr->is_host())
        return false;                          // host / solo — vanilla path untouched
    if (mgr->mirrors().is_mirror(id))          // host-driven mirror creature — allowed online
        return false;
    if (mgr->dummies().is_dummy_local(id))     // remote-player avatar proxy — allowed online
        return false;
    return true;                               // peer's own native creature/squad — block
}

bool xrr_should_hold_load()
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !xrr_world_entry().pending_world_sync())
        return false;
    if (mgr->world_sync_ready())
    {
        // Full join bulk landed and mirror NPCs have spawned — release the hold
        // and disarm so subsequent frames (and a same-frame re-poll) don't re-hold.
        xrr_world_entry().set_pending_world_sync(false);
        // Lift the shroud here, not a tick later in shroud_reconcile: this runs
        // inside the game_loaded() call that goes on to create the prompt, so the
        // player is handed input, damage and sound back in the very same frame.
        mgr->shroud_release("world ready");
        return false;
    }
    return true;
}

void xrr_on_host_save_load(const char* save_name)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (mgr) xrr_level_on_host_save_load(mgr, save_name);
}

void xrr_broadcast_game_saved(const char* save_name)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (mgr && mgr->is_host())
        mgr->broadcast_game_saved(save_name);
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

#include "entity_alive.h"

CEntityAlive* xrr_find_nearest_proxy(const Fvector& pos, float max_dist)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr) return nullptr;

    const auto& ids = mgr->dummies().host_ids();
    if (ids.empty()) return nullptr;

    CEntityAlive* best = nullptr;
    float best_dist_sq = max_dist * max_dist;

    for (u32 host_id : ids)
    {
        CObject* obj = Level().Objects.net_Find(u16(host_id));
        if (!obj) continue;
        CEntityAlive* ea = smart_cast<CEntityAlive*>(obj);
        if (!ea || !ea->g_Alive()) continue;
        float d_sq = pos.distance_to_sqr(ea->Position());
        if (d_sq < best_dist_sq)
        {
            best_dist_sq = d_sq;
            best = ea;
        }
    }
    return best;
}

float xrr_nearest_peer_dist_sq(const Fvector& pos)
{
    XrrNetManager* mgr = XrrNetManager::get();
    // Host-only: a peer never authoritatively simulates these NPCs (its copies are
    // AI-gated mirrors), so the bubble would only burn scheduler slots there. The
    // empty-cache check below also covers single-player / peerless host.
    if (!mgr || !mgr->is_host()) return -1.f;

    const xr_vector<XrrNetManager::PeerView>& pv = mgr->sched_peer_views();
    if (pv.empty()) return -1.f;

    float best = pv[0].pos.distance_to_sqr(pos);
    for (size_t i = 1; i < pv.size(); ++i)
    {
        const float d = pv[i].pos.distance_to_sqr(pos);
        if (d < best) best = d;
    }
    return best;
}

float xrr_nearest_actor_distance(const Fvector& obj_pos, float host_actor_dist)
{
    // -1 on a peer / single-player / peerless host → vanilla path untouched.
    const float peer_sq = xrr_nearest_peer_dist_sq(obj_pos);
    if (peer_sq < 0.f)
        return host_actor_dist;
    const float peer_dist = _sqrt(peer_sq);
    return (peer_dist < host_actor_dist) ? peer_dist : host_actor_dist;
}

// Crow tuning. An NPC is force-kept a full-framerate engine "crow" on the host when
// it's either inside the always-on CORE sphere of any peer (any direction — covers
// melee range and instant turns) or inside that peer's forward view WEDGE out to
// RADIUS. The wedge mirrors vanilla's "rendered → crow" rule but reconstructed from
// the peer's synced facing, so the host only pays full-framerate UpdateCL for NPCs
// the peer can actually render — not the whole sphere around them.
//
// COS2 is cos(half-angle)^2. The game's max FOV is 140 deg and full-140 users are
// rare, so we size the wedge to ~140 deg (half-angle 70, cos(70)^2 ~= 0.117) instead
// of a full hemisphere. The wedge is centered on the proxy's *body* facing, which
// tracks the camera yaw closely in first person — so a typical-FOV player (<=~100
// deg) still gets 20-30 deg of body-vs-camera margin per side, and only the rare
// full-140 user may see brief edge clipping when the body trails a fast camera turn.
// Widen toward a hemisphere with COS2 = 0, or narrow further by raising COS2 (a
// tighter wedge wants re-centering on the synced aim yaw first). Beyond RADIUS, or
// behind the peer outside the core, NPCs fall back to schedule-rate UpdateCL.
static const float XRR_PEER_CROW_CORE_SQ   =  25.f *  25.f;
static const float XRR_PEER_CROW_RADIUS_SQ = 100.f * 100.f;
static const float XRR_PEER_CROW_COS2      = 0.117f;   // ~140 deg wedge — see above

// Scope crow tier: when a peer is scoped/glassing (x8/x10 / binoculars), extend the
// force-sim bubble down a thin, long sightline so distant scoped targets advance their
// locomotion per-frame on the host (the broadcast scope tier is useless if the host
// integrates them at schedule rate). Mirror of XRR_SCOPE_TX_* in xrr_ai_broadcast.h —
// keep the two in sync. Narrow wedge → few NPCs → bounded host CPU cost.
static const float XRR_PEER_SCOPE_CROW_RADIUS_SQ = 600.f * 600.f;
static const float XRR_PEER_SCOPE_CROW_COS2      = 0.933f;   // cos(15 deg)^2 → ~30 deg wedge

// ── Per-frame crow set (plan 2 Stage A/B) ────────────────────────────────────
// The old xrr_peer_wants_crow(pos) was a PULL test: every AlwaysTheCrow call
// redid the peer loop + wedge math, and nothing had a global view of how many
// NPCs were being force-crowed. Inverted: one geometry pass per frame
// (xrr_crow_set_rebuild, from XrrNetManager::update) classifies the broadcast's
// alive-NPC registry against each PeerView and fills a membership set;
// AlwaysTheCrow becomes an O(1) id lookup. Same per-(NPC, peer) geometry as
// before — verbatim in crow_classify — so the set is exactly the population
// the old per-call test answered true for.

enum class CrowVerdict : u8 { None, Core, Wedge, Scope };

static CrowVerdict crow_classify(const Fvector& pos, const XrrNetManager::PeerView& v)
{
    Fvector to;
    to.sub(pos, v.pos);
    const float d_sq = to.square_magnitude();
    if (d_sq < XRR_PEER_CROW_CORE_SQ) return CrowVerdict::Core;  // close: any angle

    const bool within_normal = (d_sq <= XRR_PEER_CROW_RADIUS_SQ);
    const bool within_scope  = (v.scoped && d_sq <= XRR_PEER_SCOPE_CROW_RADIUS_SQ);
    if (!within_normal && !within_scope) return CrowVerdict::None;  // beyond all reach

    // Unknown facing → can't form a wedge; fall back to the sphere, but only within
    // the normal radius (never omnidirectionally crow the long scope range).
    if (v.fwd.x == 0.f && v.fwd.z == 0.f)
        return within_normal ? CrowVerdict::Wedge : CrowVerdict::None;

    // Horizontal wedge test, sqrt-free. fwd is unit-length in XZ, so
    // dot == horiz_dist * cos(angle); compare squared against cos2 * horiz_sq.
    const float dot = to.x * v.fwd.x + to.z * v.fwd.z;
    if (dot <= 0.f) return CrowVerdict::None;                      // behind the peer
    const float horiz_sq = to.x * to.x + to.z * to.z;

    // Normal ~140 deg wedge — bounded to the 100 m reach.
    if (within_normal && dot * dot >= XRR_PEER_CROW_COS2 * horiz_sq)
        return CrowVerdict::Wedge;
    // Scope tier: thin ~30 deg sightline extended to the scope reach.
    if (within_scope && dot * dot >= XRR_PEER_SCOPE_CROW_COS2 * horiz_sq)
        return CrowVerdict::Scope;
    return CrowVerdict::None;
}

namespace {
    // Sorted membership vector (plan 81 W8). Rebuilt every frame; xr_vector keeps
    // its capacity across clear(), so steady-state rebuilds are allocation-free —
    // the old unordered_set paid a node allocation per insert per frame.
    xr_vector<u16> s_crow_set;
}

void xrr_crow_set_clear()
{
    if (!s_crow_set.empty()) s_crow_set.clear();
    // Zero the crow snapshots so the [xrr-stats] line reads 0 while peerless
    // instead of a stale count from the last window that had peers (review nit).
    XrrPerfStats& st = xrr_stats();
    st.crow_forced = 0;
    st.crow_core = st.crow_wedge = st.crow_scope = st.crow_dummy = 0;
    st.crow_vanilla = 0;
    st.crow_peak = st.crow_wedge_peak = 0;
}

void xrr_crow_set_rebuild()
{
    s_crow_set.clear();
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host() || !g_pGameLevel) return;
    const xr_vector<XrrNetManager::PeerView>& pv = mgr->sched_peer_views();
    if (pv.empty()) return;

    // Player dummies are ALWAYS members: a peer's own proxy sits at that peer's
    // position (dist 0 < core), so the old position test force-crowed every
    // dummy whenever peers existed. Keeps proxy locomotion + prop contact
    // physics full-rate; their held weapons crow through owner-id membership.
    for (u32 hid : mgr->dummies().host_ids())
        s_crow_set.push_back(static_cast<u16>(hid));
    const u32 n_dummy = static_cast<u32>(s_crow_set.size());  // every member so far is a dummy

    u32 n_core = 0, n_wedge = 0, n_scope = 0;   // per-tier crow counts
    u32 n_vanilla = 0;                          // reference: vanilla host-camera crows
    const size_t np = pv.size();

    for (const auto& kv : mgr->ai_broadcast().alive_npcs())
    {
        const u16 id = static_cast<u16>(kv.first);
        // Dedup vs the dummy prefix only — each alive-NPC id is visited once, so
        // the NPC loop itself cannot produce duplicates.
        if (std::find(s_crow_set.begin(), s_crow_set.begin() + n_dummy, id)
            != s_crow_set.begin() + n_dummy) continue;
        CObject* obj = Level().Objects.net_Find(id);
        if (!obj) continue;
        const Fvector pos = obj->Position();

        // Vanilla reference (observation only — never touches the crow set): would
        // the HOST's own stock rules crow this NPC? camera < 30 m, or host-rendered
        // within 60 m (CROW_RADIUS / CROW_RADIUS2, xr_object.cpp). Lets us read the
        // co-op crow load against what vanilla-solo force-crows from the host view.
        // Diagnostics only → runs only while the perf probe collects it (W8).
        if (g_xrr_perf_probe)
        {
            const float cam_sq = Device.vCameraPosition.distance_to_sqr(pos);
            if (cam_sq < 30.f * 30.f
                || (obj->Visual() && obj->Visual()->getVisData().hom_frame + 2 > Device.dwFrame
                    && cam_sq < 60.f * 60.f))
                ++n_vanilla;
        }

        for (size_t i = 0; i < np; ++i)
        {
            const CrowVerdict cv = crow_classify(pos, pv[i]);
            if (cv == CrowVerdict::None) continue;

            s_crow_set.push_back(id);
            if      (cv == CrowVerdict::Core)  ++n_core;
            else if (cv == CrowVerdict::Scope) ++n_scope;
            else                               ++n_wedge;
            break;
        }
    }
    std::sort(s_crow_set.begin(), s_crow_set.end());   // for the binary_search lookup

    XrrPerfStats& st = xrr_stats();
    st.crow_forced = static_cast<u32>(s_crow_set.size());
    st.crow_core   = n_core;
    st.crow_wedge  = n_wedge;
    st.crow_scope  = n_scope;
    st.crow_vanilla = n_vanilla;
    st.crow_dummy  = n_dummy;
    if (st.crow_forced > st.crow_peak)       st.crow_peak = st.crow_forced;
    if (n_wedge        > st.crow_wedge_peak) st.crow_wedge_peak = n_wedge;
}

bool xrr_peer_wants_crow_id(u16 id)
{
    return !s_crow_set.empty()
        && std::binary_search(s_crow_set.begin(), s_crow_set.end(), id);
}

void xrr_stat_sched_bubble_hit()
{
    ++xrr_stats().sched_bubble_hits;
}

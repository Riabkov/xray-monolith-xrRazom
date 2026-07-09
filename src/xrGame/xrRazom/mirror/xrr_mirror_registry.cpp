#include "stdafx.h"
#include "pch_script.h"
#include "xrr_mirror_registry.h"
#include "xrr_mirror_apply.h"   // xrr_erase_monster_ability_state
#include "../net/xrr_net_manager.h"
#include "../core/xrr_engine_bridge.h"
#include "../core/xrr_perf_stats.h"   // crow_forced / sched_bubble counters
#include "../ai/xrr_ai_broadcast.h"   // alive-NPC registry — crow-set population
#include "xrr_mirror_lean.h"
#include "../sync/xrr_entity_release.h"
#include "../sync/xrr_sync_uid.h"
#include "../../xrEngine/xr_object_list.h"  // net_Find — crow-set rebuild
#include "../../xrEngine/vis_common.h"      // vis_data::hom_frame — peer render-visibility
#include "ai_space.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "Actor.h"               // Actor() — target of mirror→actor goodwill
#include "relation_registry.h"   // RELATION_REGISTRY().SetGoodwill (mirror crosshair colour)

// ── Host-side sync-uid allocator (xrr_sync_uid.h) ────────────────────────────
// Lives here next to xrr_nearest_actor_distance — both are host-side free
// helpers that physically belong to the same TU as the mirror registry. Monotonic
// u32, never reused within a session; uid 0 = none. See header for the rationale.
namespace {
    u32                          s_next_uid = 1;
    std::unordered_map<u32, u32> s_host_to_uid;   // host server id → uid
    std::unordered_map<u32, u32> s_uid_to_host;   // uid → host server id
}

u32 xrr_uid_for_host_id(u32 host_id)
{
    auto it = s_host_to_uid.find(host_id);
    if (it != s_host_to_uid.end())
        return it->second;
    const u32 uid = s_next_uid++;
    s_host_to_uid[host_id] = uid;
    s_uid_to_host[uid]     = host_id;
    return uid;
}

u32 xrr_host_id_for_uid(u32 uid)
{
    auto it = s_uid_to_host.find(uid);
    return (it != s_uid_to_host.end()) ? it->second : u32(0);
}

void xrr_release_uid_for_host_id(u32 host_id)
{
    auto it = s_host_to_uid.find(host_id);
    if (it == s_host_to_uid.end())
        return;
    s_uid_to_host.erase(it->second);
    s_host_to_uid.erase(it);
}

void xrr_sync_uid_reset()
{
    s_host_to_uid.clear();
    s_uid_to_host.clear();
    s_next_uid = 1;
}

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

bool MirrorRegistry::is_mirror(u16 client_id) const
{
    return m_client_ids.count(client_id) != 0;
}

void MirrorRegistry::add(u32 sync_uid, u32 host_id, u16 client_id)
{
    m_client_ids.insert(client_id);
    if (sync_uid != 0)
    {
        m_uid_to_client[sync_uid]  = client_id;
        m_client_to_uid[client_id] = sync_uid;
    }
    m_host_to_client[host_id] = client_id;
    m_client_to_host[client_id] = host_id;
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

    m_client_ids.erase(client_id);

    // Erase the host-id maps — but only clear the forward entry if it still points
    // to THIS client. A recycled host_id may already have been re-pointed to a newer
    // mirror (online beat a delayed release); tearing this older/dead client down
    // must not nuke the live one's mapping. (The uid path below has no such hazard —
    // uids are never reused — which is the whole point of the rework.)
    auto hit = m_client_to_host.find(client_id);
    if (hit != m_client_to_host.end())
    {
        const u32 h = hit->second;
        auto fwd = m_host_to_client.find(h);
        if (fwd != m_host_to_client.end() && fwd->second == client_id)
            m_host_to_client.erase(fwd);
        m_client_to_host.erase(hit);
    }
    for (auto dit = m_dead_host_to_client.begin(); dit != m_dead_host_to_client.end(); )
    {
        if (dit->second == client_id) dit = m_dead_host_to_client.erase(dit);
        else ++dit;
    }

    // Erase the uid maps (primary identity).
    auto uit = m_client_to_uid.find(client_id);
    if (uit != m_client_to_uid.end())
    {
        m_uid_to_client.erase(uit->second);
        m_client_to_uid.erase(uit);
    }

    m_last_flags.erase(client_id);
    m_last_body_state.erase(client_id);
    m_last_mental_state.erase(client_id);
    xrr_erase_monster_ability_state(client_id);
}

void MirrorRegistry::remove(u32 host_id)
{
    const u16 cid = client_id_including_dead(host_id);
    if (cid != u16(-1))
        remove_client(cid);
    else
        m_dead_host_to_client.erase(host_id);   // stale dead entry, no live client
}

void MirrorRegistry::remove_by_uid(u32 sync_uid)
{
    auto it = m_uid_to_client.find(sync_uid);
    if (it != m_uid_to_client.end())
        remove_client(it->second);
}

void MirrorRegistry::move_to_dead(u32 host_id)
{
    auto it = m_host_to_client.find(host_id);
    if (it == m_host_to_client.end())
        return;   // not a live mirror — leave any existing dead mapping intact

    const u16 client_id = it->second;

    // The mirror becomes a corpse — do NOT wipe its inventory here. The corpse keeps
    // its items and reconcile_container (CONTAINER_CONTENTS, which the host defers
    // until the dropped weapon has physically left the NPC) is authoritative for
    // corpse loot: it keeps matched items, spawns host-only loot, and releases surplus
    // — including the active weapon the host dropped to the world via WORLD_ITEM_SPAWN.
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
    // corpse for reconcile to own, and this makes the WORLD_ITEM_SPAWN-side
    // release_weapon a no-op so the weapon is released exactly once (by reconcile).
    m_weapons.erase(client_id);

    // Stop treating it as a LIVE mirror: AI-state deltas no longer apply, and
    // xrr_on_entity_die must see is_mirror()==false during Die() so it doesn't misreport
    // the peer as the killer. Keep the id mapping in the dead table so corpse container
    // sync can still translate host->client ids (client_id_including_dead).
    xrr_invalidate_mirror_lean(client_id);
    m_client_ids.erase(client_id);
    m_client_to_host.erase(client_id);
    m_last_flags.erase(client_id);
    m_last_body_state.erase(client_id);
    m_last_mental_state.erase(client_id);
    xrr_erase_monster_ability_state(client_id);
    m_host_to_client.erase(it);

    m_dead_host_to_client[host_id] = client_id;
}

void MirrorRegistry::clear()
{
    // Release all mirror weapon alife entities before clearing the registry.
    // A bare clear() discards IDs without releasing, leaving weapon items live and
    // parented to their stalker when level teardown fires setDestroy — that causes
    // "incorrect destroy sequence" errors and a crash during level unload.
    // This teardown path always runs while the level is still up (disconnect fires
    // before level destruction), so release_weapon's alife guards succeed.
    {
        xr_vector<u16> clients;
        clients.reserve(m_weapons.size());
        for (const auto& kv : m_weapons)
            clients.push_back(kv.first);
        for (u16 cid : clients)
            release_weapon(cid);
    }

    // Release all mirror torches before clearing — same alife-release reasoning
    // as mirror weapons above.
    {
        xr_vector<u16> clients;
        clients.reserve(m_torches.size());
        for (const auto& kv : m_torches)
            clients.push_back(kv.first);
        for (u16 cid : clients)
            release_torch(cid);
    }

    // Release all mirror cosmetic props — same alife-release reasoning.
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

    for (u16 cid : m_client_ids)
        xrr_invalidate_mirror_lean(cid);

    m_client_ids.clear();
    m_uid_to_client.clear();
    m_client_to_uid.clear();
    m_host_to_client.clear();
    m_client_to_host.clear();
    m_dead_host_to_client.clear();
    m_last_flags.clear();
    m_last_body_state.clear();
    m_last_mental_state.clear();
    xrr_clear_monster_ability_state();
    m_weapons.clear();
    m_detector_sections.clear();
    m_torches.clear();
    m_props.clear();
    m_actor_goodwill.clear();
    m_pending_slot_activations.clear();
    m_pending_weapon_changes.clear();
    m_pending_torch_switches.clear();
    m_pending_spawns.clear();
    m_pending_setups.clear();
    m_pending_grenades.clear();
    m_pending_dead.clear();
    m_pending_released.clear();
    m_deferred_equipped.clear();
}

u16 MirrorRegistry::client_id(u32 host_id) const
{
    auto it = m_host_to_client.find(host_id);
    return (it != m_host_to_client.end()) ? it->second : u16(-1);
}

u32 MirrorRegistry::host_id(u16 client_id) const
{
    auto it = m_client_to_host.find(client_id);
    return (it != m_client_to_host.end()) ? it->second : u32(0);
}

u16 MirrorRegistry::client_id_by_uid(u32 sync_uid) const
{
    auto it = m_uid_to_client.find(sync_uid);
    return (it != m_uid_to_client.end()) ? it->second : u16(-1);
}

u32 MirrorRegistry::uid_of_client(u16 client_id) const
{
    auto it = m_client_to_uid.find(client_id);
    return (it != m_client_to_uid.end()) ? it->second : u32(0);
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

void MirrorRegistry::set_actor_goodwill(u32 sync_uid, s32 goodwill)
{
    if (sync_uid == 0) return;
    m_actor_goodwill[sync_uid] = goodwill;        // hold for a not-yet-online mirror
    const u16 cid = client_id_by_uid(sync_uid);
    if (cid != u16(-1))
        apply_mirror_goodwill_toward_actor(cid, goodwill);
}

void MirrorRegistry::apply_actor_goodwill(u16 client_id)
{
    const u32 uid = uid_of_client(client_id);
    if (uid == 0) return;
    auto it = m_actor_goodwill.find(uid);
    if (it != m_actor_goodwill.end())
        apply_mirror_goodwill_toward_actor(client_id, it->second);
}

u16 MirrorRegistry::client_id_including_dead(u32 host_id) const
{
    u16 cid = client_id(host_id);
    if (cid != u16(-1))
        return cid;
    auto it = m_dead_host_to_client.find(host_id);
    return (it != m_dead_host_to_client.end()) ? it->second : u16(-1);
}

u32 MirrorRegistry::host_id_including_dead(u16 client_id) const
{
    u32 hid = host_id(client_id);
    if (hid != u32(0))
        return hid;
    // O(n) scan over dead table — bounded by kills per session (typically < 50).
    for (const auto& kv : m_dead_host_to_client)
    {
        if (kv.second == client_id)
            return kv.first;
    }
    return u32(0);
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
    return mgr && mgr->is_player_dummy_local(id);
}

// A peer-side mirror that has died (move_to_dead cleared it from the live set but
// its uid mapping persists). Used by CAI_Stalker::Hit / CBaseMonster::Hit to relay
// a peer's shot on a CORPSE to the host (which shoves the authoritative ragdoll;
// CORPSE_POSE streams the reaction back). Distinct from xrr_is_mirror_npc, which is
// false for corpses. No-op (false) outside an active session, so vanilla is untouched.
bool xrr_is_mirror_corpse(u16 id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active()) return false;
    MirrorRegistry& m = mgr->mirrors();
    return !m.is_mirror(id) && m.uid_of_client(id) != 0;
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
    for (u32 host_id : mgr->player_dummy_host_ids())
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
    u32 hid = mgr->mirrors().host_id(local_id);
    if (hid != 0) mgr->mirrors().remove(hid);
}

void xrr_send_entity_released(u16 host_id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (mgr && mgr->is_session_active() && mgr->is_host())
        mgr->rpc_entity_released(host_id);
}

void xrr_tick(lua_State* L)
{
    if (XrrNetManager* mgr = XrrNetManager::get())
        mgr->update(L);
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
    mgr->snapshot_all_proxy_relations();
    mgr->peer_db().save(save_name);
}

void xrr_on_alife_load(const char* game_name, bool loaded_from_save)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr) return;
    // Sidecar = single source of truth: PeerDb always mirrors the world that
    // was just created. See XrrNetManager::on_alife_load / bridge contract.
    mgr->on_alife_load(game_name, loaded_from_save);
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
    if (mgr->is_player_dummy_local(id))        // remote-player avatar proxy — allowed online
        return false;
    return true;                               // peer's own native creature/squad — block
}

bool xrr_should_hold_load()
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->pending_world_sync())
        return false;
    if (mgr->world_sync_ready())
    {
        // Full join bulk landed and mirror NPCs have spawned — release the hold
        // and disarm so subsequent frames (and a same-frame re-poll) don't re-hold.
        mgr->set_pending_world_sync(false);
        return false;
    }
    return true;
}

void xrr_on_host_save_load(const char* save_name)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (mgr) mgr->on_host_save_load(save_name);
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

#include "Level.h"
#include "entity_alive.h"

CEntityAlive* xrr_find_nearest_proxy(const Fvector& pos, float max_dist)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr) return nullptr;

    const auto& ids = mgr->player_dummy_host_ids();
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
    std::unordered_set<u16> s_crow_set;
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
    for (u32 hid : mgr->player_dummy_host_ids())
        s_crow_set.insert(static_cast<u16>(hid));
    const u32 n_dummy = static_cast<u32>(s_crow_set.size());  // every member so far is a dummy

    u32 n_core = 0, n_wedge = 0, n_scope = 0;   // per-tier crow counts
    u32 n_vanilla = 0;                          // reference: vanilla host-camera crows
    const size_t np = pv.size();

    for (const auto& kv : mgr->ai_broadcast().alive_npcs())
    {
        const u16 id = static_cast<u16>(kv.first);
        if (s_crow_set.count(id)) continue;
        CObject* obj = Level().Objects.net_Find(id);
        if (!obj) continue;
        const Fvector pos = obj->Position();

        // Vanilla reference (observation only — never touches the crow set): would
        // the HOST's own stock rules crow this NPC? camera < 30 m, or host-rendered
        // within 60 m (CROW_RADIUS / CROW_RADIUS2, xr_object.cpp). Lets us read the
        // co-op crow load against what vanilla-solo force-crows from the host view.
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

            s_crow_set.insert(id);
            if      (cv == CrowVerdict::Core)  ++n_core;
            else if (cv == CrowVerdict::Scope) ++n_scope;
            else                               ++n_wedge;
            break;
        }
    }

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
    return !s_crow_set.empty() && s_crow_set.count(id) != 0;
}

void xrr_stat_sched_bubble_hit()
{
    ++xrr_stats().sched_bubble_hits;
}

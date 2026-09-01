#include "stdafx.h"
#include "pch_script.h"
#include "xrr_world_objects.h"
#include "xrr_world_seed.h"
#include "xrr_mirror_map.h"
#include "xrr_entity_release.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_net_rpc.h"
#include "../core/xrr_buf.h"
#include "../ai/xrr_ai_broadcast.h"   // XRR_BULK_CHUNK_BYTES
#include "Level.h"
#include "GameObject.h"
#include "PhysicsShellHolder.h"
#include "ai_space.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "xrServer_Objects_ALife.h"
#include "xrServer_Objects_ALife_Items.h"
#include "xrServer_Objects_ALife_Monsters.h"
#include "../../xrphysics/PhysicsShell.h"
#include "../../xrServerEntities/PHSynchronize.h"
#include <cstring>

extern CSE_Abstract* CALifeSimulator__spawn_item2(
    CALifeSimulator* self, LPCSTR section, const Fvector& position,
    u32 level_vertex_id, GameGraph::_GRAPH_ID game_vertex_id,
    ALife::_OBJECT_ID id_parent);

// ── Filter ─────────────────────────────────────────────────────────────────

// Deployed sleep placeables (sleeping bag / tent). These are owned end to end by
// the stash channel (XrrPdaSync), which replicates them by POSITION off their
// ui_pda2_actor_sleep_location map spot — the deployer sees their own bed even
// when the other player is far away and the host's copy is therefore offline.
// World-object sync is online-only, so it can neither cover that far case nor be
// allowed to also mirror them (that produced two beds for one deploy). Excluding
// them here keeps a single owner across every path this filter gates (online
// broadcast, join auth walk, remove/release guard).
bool xrr_is_sleep_deployable_section(pcstr sec)
{
    return sec && (0 == xr_strcmp(sec, "ph_sleepbag") || 0 == xr_strcmp(sec, "ph_tent"));
}

bool xrr_is_world_object_se(CSE_Abstract* se)
{
    if (!se || se->ID_Parent != u16(-1)) return false;
    if (!smart_cast<CSE_PHSkeleton*>(se)) return false;            // physics-skeleton mixin
    if (smart_cast<CSE_ALifeItem*>(se)) return false;              // items have their own channel
    if (smart_cast<CSE_ALifeCreatureAbstract*>(se)) return false;  // NPCs / monsters
    if (smart_cast<CSE_ALifeHelicopter*>(se)) return false;        // helis: own channel (xrr_heli_sync)
    if (xrr_is_sleep_deployable_section(se->s_name.c_str())) return false;  // stash channel owns beds
    return true;
}

// ── Deferred peer-side transform fixup ────────────────────────────────────
// Peer's alife spawn → add_online is asynchronous: the CGameObject pops up
// next frame.  Stash the host's authoritative transform and apply it once
// the shell exists; mirrors the world-items pattern but carries a rotation
// (debris arrives in arbitrary orientation).

struct PendingObjectFixup
{
    u16     local_id;
    Fvector pos;
    Fquaternion quat;
    u32     frame;
};
static xr_vector<PendingObjectFixup> s_pending_fixups;

// ── Helpers ────────────────────────────────────────────────────────────────

static void write_object_fields(XrrWriter& w, CSE_Abstract* se)
{
    CSE_ALifeDynamicObjectVisual* dyn = smart_cast<CSE_ALifeDynamicObjectVisual*>(se);
    const Fvector pos = se->o_Position;
    const u32 lvid = dyn ? dyn->m_tNodeID  : 0;
    const u16 gvid = dyn ? dyn->m_tGraphID : 0;

    // Pull pivot position from the live CGameObject (not sync->get_State —
    // that returns the body COM, which when used as o_Position on peer
    // offsets the spawned shell by mass_center).  Rotation comes from
    // get_State (body rotation == pivot rotation since mass_center is a
    // translation offset only).  Debris is created online so the shell
    // already exists when this runs.
    Fquaternion quat;
    quat.x = 0.f; quat.y = 0.f; quat.z = 0.f; quat.w = 1.f;
    Fvector live_pos = pos;
    if (g_pGameLevel)
    {
        if (CObject* obj = Level().Objects.net_Find(static_cast<u16>(se->ID)))
        {
            live_pos = obj->Position();
            if (CGameObject* go = smart_cast<CGameObject*>(obj))
            {
                if (CPhysicsShellHolder* psh = go->cast_physics_shell_holder())
                {
                    if (psh->PHGetSyncItemsNumber() > 0)
                    {
                        if (CPHSynchronize* sync = psh->PHGetSyncItem(0))
                        {
                            SPHNetState st;
                            sync->get_State(st);
                            quat = st.quaternion;
                        }
                    }
                }
            }
        }
    }

    w.w_u32(static_cast<u32>(se->ID));
    w.w_str(se->s_name.c_str());
    CSE_Visual* vis = smart_cast<CSE_Visual*>(se);
    pcstr visual = vis ? vis->get_visual() : "";
    w.w_str(visual ? visual : "");
    w.w_f32(live_pos.x); w.w_f32(live_pos.y); w.w_f32(live_pos.z);
    w.w_f32(quat.x); w.w_f32(quat.y); w.w_f32(quat.z); w.w_f32(quat.w);
    w.w_u32(lvid);
    w.w_u16(gvid);
}

static void broadcast_world_object_spawn(CSE_Abstract* se)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active() || !mgr->is_host()) return;

    XrrWriter w;
    write_object_fields(w, se);
    mgr->send_rpc_all(XrrMsgType::WORLD_OBJECT_SPAWN, w.buf);

    // Ensure host's physics broadcaster starts tracking the prop immediately.
    // Debris is born already-moving (NotificatePart applied impulse + inherited
    // velocity), so without an explicit mark it might escape the 1 Hz proximity
    // scan window entirely and the peer's mirror would freeze at spawn pose.
    mgr->phys_broadcast().mark_interesting(static_cast<u16>(se->ID));
}

static void broadcast_world_object_remove(u16 object_id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active() || !mgr->is_host()) return;

    // Section fingerprint — same contract as broadcast_world_item_remove:
    // the peer releases only a local SE that wears this section, so a raw-id
    // collision can no longer resolve a remove onto an unrelated entity.
    pcstr section = "";
    if (const CALifeSimulator* alife = ai().get_alife())
        if (CSE_Abstract* se = alife->objects().object(object_id, true))
            section = se->s_name.c_str();

    XrrWriter w;
    w.w_u32(static_cast<u32>(object_id));
    w.w_str(section);
    mgr->send_rpc_all(XrrMsgType::WORLD_OBJECT_REMOVE, w.buf);
}

static void release_local_object(u16 local_id)
{
    const CALifeSimulator* alife = ai().get_alife();
    if (!alife) return;

    CSE_Abstract* se = alife->objects().object(local_id, true);
    if (!se) return;

    // Channel-ownership guard: local_id may come from the remove handler's
    // identity fallback (raw HOST id == whatever local entity wears that
    // number — runtime id pools recycle independently per side, so collisions
    // are routine and differ per peer). Only release what this channel owns:
    // a genuine world-object SE. A mirror NPC / proxy / item wearing a
    // colliding id must survive a stray remove.
    if (!xrr_is_world_object_se(se))
    {
        Msg("![xrRazom] WorldObjectRemove BLOCKED: local=%u sec=%s parent=%u — not a world object",
            local_id, se->s_name.c_str(), se->ID_Parent);
        return;
    }

    // Seed-owned identity fixture: installed by the world seed into the peer's
    // OWN registry, whose a-life manages its lifecycle. A WORLD_OBJECT_REMOVE
    // for it is a host offline edge (this message can't tell offline from
    // destroy) — the destroy voice for the seed set is STATIC_RELEASED.
    // Mirrors minted by spawn_world_object fail the predicate on flCanSave,
    // all.spawn statics on m_tSpawnID, so both keep the current lifecycle.
    if (xrr_is_static_world_seed_se(se))
        return;

    // Peer-side: drop any phys-sync state tied to this entity.  Host's
    // hook fires from xrServer event processing; peer has no equivalent
    // bridge so we clean up explicitly here.  Idempotent — no-op if the
    // id was never tracked.
    if (XrrNetManager* mgr = XrrNetManager::get())
        mgr->phys_broadcast().on_object_destroyed(local_id);

    xrr_release_entity(local_id);
}

// Spawn a host-originated world object on peer and record host_id → local_id.
// `visual` may be empty for ordinary CSE_ALifeObjectPhysic (visual comes from
// the section ltx); for debris it is the per-piece destroyed_vis_name override.
static void spawn_world_object(u32 host_id, const char* section, const char* visual,
                                const Fvector& pos, const Fquaternion& quat,
                                u32 lvid, u16 gvid)
{
    CALifeSimulator* alife = const_cast<CALifeSimulator*>(ai().get_alife());
    if (!alife) return;

    const u16 adopt = xrr_adopt_host_id(host_id, section);
    CSE_Abstract* se = alife->spawn_item(section, pos, lvid, gvid, u16(-1), true, adopt);
    if (!se) return;

    if (visual && visual[0])
    {
        if (CSE_Visual* v = smart_cast<CSE_Visual*>(se))
            v->set_visual(visual);
    }

    // Host-authoritative mirror — never serialize into the peer's local save
    // (matches mirror/proxy/stash-box flCanSave policy). It is re-sent by
    // WORLD_OBJECT_SPAWN whenever the host's copy comes online; a saved copy
    // resurrects as an untracked ghost prop.
    if (CSE_ALifeObject* ao = smart_cast<CSE_ALifeObject*>(se))
        ao->m_flags.set(CSE_ALifeObject::flCanSave, FALSE);

    CSE_ALifeDynamicObject* dyn = smart_cast<CSE_ALifeDynamicObject*>(se);
    if (dyn && !dyn->m_bOnline)
    {
        alife->add_online(dyn, true);
        s_pending_fixups.push_back({ se->ID, pos, quat, Device.dwFrame });
    }
}

// Identity link if peer's local alife already has the same host_id with a
// matching section.  Otherwise caller must release-and-respawn (section
// mismatch) or spawn-fresh-with-local-id (no match).
static bool try_link_existing_world_object(u32 host_id, const char* section)
{
    const CALifeSimulator* alife = ai().get_alife();
    if (!alife) return false;

    CSE_Abstract* existing = alife->objects().object(static_cast<u16>(host_id), true);
    if (!existing) return false;
    if (existing->ID_Parent != u16(-1)) return false;
    if (xr_strcmp(existing->s_name.c_str(), section) != 0)
    {
        Msg("![xrRazom] WorldObject link: section mismatch id=%u local=%s wire=%s",
            host_id, existing->s_name.c_str(), section);
        return false;
    }

    return true;
}

// ── Host-side hooks (called from xrr_alife_send.cpp / engine hooks) ──────

void xrr_on_world_object_online(u16 object_id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active() || !mgr->is_host()) return;

    const CALifeSimulator* alife = ai().get_alife();
    if (!alife) return;

    CSE_Abstract* se = alife->objects().object(object_id, true);

    // Ownership split: a persistent fixture is the seed's, and only the seed
    // carries what it needs (the CSE state packet — a hanging lamp's light data
    // lives nowhere else — plus the se_object blob, and real level vertices).
    // This channel keeps transient physics debris, where its lossy-but-immediate
    // shape is the right one; the seed owns the join half outright.
    if (xrr_is_static_world_seed_se(se))
    {
        xrr_send_world_seed_delta(se);
        return;
    }

    if (!xrr_is_world_object_se(se)) return;

    broadcast_world_object_spawn(se);
}

void xrr_on_world_object_destroy(u16 object_id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active() || !mgr->is_host()) return;

    // Before the level-unload guard and the channel filter: the seed's delta
    // bookkeeping must forget this id on every destroy path, or a recycled id
    // inherits the suppression. Cheap, and a no-op for ids it never held.
    xrr_world_seed_forget(object_id);

    // Level-unload teardown guard (matching xrr_on_alife_npc_offline): don't
    // volley removes for the departing level's ids at peers mid-transition.
    if (!g_pGameLevel) return;

    mgr->phys_broadcast().on_object_destroyed(object_id);

    const CALifeSimulator* alife = ai().get_alife();
    if (!alife) return;

    CSE_Abstract* se = alife->objects().object(object_id, true);
    if (!xrr_is_world_object_se(se)) return;

    broadcast_world_object_remove(object_id);
}

void xrr_on_world_object_offline(u16 object_id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active() || !mgr->is_host()) return;

    // Level-unload teardown guard — see xrr_on_world_object_destroy.
    if (!g_pGameLevel) return;

    mgr->phys_broadcast().on_object_destroyed(object_id);

    const CALifeSimulator* alife = ai().get_alife();
    if (!alife) return;

    CSE_Abstract* se = alife->objects().object(object_id, true);
    if (!xrr_is_world_object_se(se)) return;

    broadcast_world_object_remove(object_id);
}

// ── Per-frame deferred transform fixup (peer-side) ────────────────────────
// Invoked from xrr_world_items_update (cheaper than wiring a second per-tick
// site); world_items and world_objects share the engine update plumbing.
// Declared in xrr_world_objects.h, called from xrr_world_items_update below.

static void apply_pending_fixups()
{
    if (s_pending_fixups.empty()) return;
    const u32 now = Device.dwFrame;

    auto w = s_pending_fixups.begin();
    for (auto r = s_pending_fixups.begin(); r != s_pending_fixups.end(); ++r)
    {
        if (now <= r->frame) { if (w != r) *w = std::move(*r); ++w; continue; }

        CObject* obj = Level().Objects.net_Find(r->local_id);
        CPhysicsShellHolder* psh = obj ? smart_cast<CGameObject*>(obj)->cast_physics_shell_holder() : nullptr;
        if (psh && psh->PPhysicsShell() && psh->PHGetSyncItemsNumber() > 0)
        {
            // Position is already correct — spawn_item wrote pivot into
            // o_Position and net_Spawn built the shell at pivot+mass_center — so
            // only the orientation override is left. SetGlTransformDynamic takes
            // a BONE-space (pivot) matrix and adds mass_center internally.
            // Do NOT use set_State here (it writes the BODY to pivot pose, off by
            // mass_center) or push_kinematic_snapshot with pivot (it expects COM).
            Fmatrix m;
            m.mk_xform(r->quat, r->pos);
            psh->XFORM().set(m);
            psh->PPhysicsShell()->SetGlTransformDynamic(m);
            continue;
        }

        if (now - r->frame <= 60)
        {
            if (w != r) *w = std::move(*r);
            ++w;
        }
    }
    s_pending_fixups.erase(w, s_pending_fixups.end());
}

// Public hook called from xrr_world_items_update each tick.
void xrr_world_objects_tick()
{
    apply_pending_fixups();
}

// ── Peer-side handlers ────────────────────────────────────────────────────

void xrr_handle_world_object_spawn(XrrReader& rd)
{
    const u32 host_id = rd.r_u32();
    XrrStrView section = rd.r_str();
    XrrStrView visual  = rd.r_str();
    const float x = rd.r_f32(), y = rd.r_f32(), z = rd.r_f32();
    Fquaternion quat;
    quat.x = rd.r_f32(); quat.y = rd.r_f32();
    quat.z = rd.r_f32(); quat.w = rd.r_f32();
    const u32 lvid = rd.r_u32();
    const u16 gvid = rd.r_u16();
    if (!rd.good()) return;

    char sec_buf[128], vis_buf[256];
    xrr_copy_strview(sec_buf, section);
    xrr_copy_strview(vis_buf, visual);

    // try_link_existing_world_object already checks whether a local entity for
    // this host id exists and still wears the wire section — the same real
    // object under identity, so no separate staleness guard is needed here.
    if (try_link_existing_world_object(host_id, sec_buf)) return;

    spawn_world_object(host_id, sec_buf, vis_buf, {x, y, z}, quat, lvid, gvid);
}

void xrr_handle_world_object_remove(XrrReader& rd)
{
    const u32 host_id = rd.r_u32();
    XrrStrView wire_sec = rd.r_str();
    if (!rd.good()) return;

    char sec_buf[128];
    xrr_copy_strview(sec_buf, wire_sec);

    const CALifeSimulator* alife = ai().get_alife();
    if (!alife) return;

    // The section fingerprint is REQUIRED for a release — protocol note 13's
    // guarantee ("peer releases only a section-matched local SE"). A remove
    // that carries no section — emitted defensively when the host's SE is
    // already gone — does nothing instead of releasing on a bare id; the join
    // auth and the container reconcile clean up anything that leaves behind.
    if (!g_pGameLevel || !sec_buf[0]) return;
    CSE_Abstract* se = alife->objects().object(static_cast<u16>(host_id), true);
    if (!se) return;
    if (xr_strcmp(se->s_name.c_str(), sec_buf) != 0)
    {
        Msg("[xrRazom] WorldObjectRemove: host=%u wire=%s vs local %s — id collision, skip",
            host_id, sec_buf, se->s_name.c_str());
        return;
    }
    release_local_object(static_cast<u16>(host_id));
}

// ── Reset / clear (called from session-end + level-transition orchestration) ──

void xrr_world_objects_clear()
{
    s_pending_fixups.clear();
}

void xrr_world_objects_reset_maps()
{
    s_pending_fixups.clear();
}

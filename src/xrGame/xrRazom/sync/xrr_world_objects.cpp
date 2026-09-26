#include "stdafx.h"
#include "pch_script.h"
#include "xrr_world_objects.h"
#include "xrr_world_seed.h"
#include "xrr_mirror_map.h"
#include "xrr_entity_release.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_net_rpc.h"
#include "../core/xrr_buf.h"
#include "../ai/xrr_ai_broadcast.h"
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

// Filter

// Beds the stash channel replicates by position, even while the host's copy is
// offline; a second owner here would mirror each deployed bed twice.
bool xrr_is_sleep_deployable_section(pcstr sec)
{
    return sec && (0 == xr_strcmp(sec, "ph_sleepbag") || 0 == xr_strcmp(sec, "ph_tent"));
}

bool xrr_is_world_object_se(CSE_Abstract* se)
{
    if (!se || se->ID_Parent != u16(-1)) return false;
    if (!smart_cast<CSE_PHSkeleton*>(se)) return false;
    if (smart_cast<CSE_ALifeItem*>(se)) return false;              // items have their own channel
    if (smart_cast<CSE_ALifeCreatureAbstract*>(se)) return false;
    if (smart_cast<CSE_ALifeHelicopter*>(se)) return false;        // helis have their own channel
    if (xrr_is_sleep_deployable_section(se->s_name.c_str())) return false;  // stash channel owns beds
    return true;
}

// Deferred peer-side transform fixup
// The peer's add_online is asynchronous: the CGameObject appears next frame, so
// the host's transform is applied once the shell exists.

struct PendingObjectFixup
{
    u16     local_id;
    Fvector pos;
    Fquaternion quat;
    u32     frame;
};
static xr_vector<PendingObjectFixup> s_pending_fixups;

// Helpers

static void write_object_fields(XrrWriter& w, CSE_Abstract* se)
{
    CSE_ALifeDynamicObjectVisual* dyn = smart_cast<CSE_ALifeDynamicObjectVisual*>(se);
    const Fvector pos = se->o_Position;
    const u32 lvid = dyn ? dyn->m_tNodeID  : 0;
    const u16 gvid = dyn ? dyn->m_tGraphID : 0;

    // Position comes from the live CGameObject, not sync->get_State — that
    // returns the body COM, which as o_Position would offset the spawned
    // shell by mass_center. Rotation is unaffected, so get_State is fine for it.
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
    w.w_vec3(live_pos);
    w.w_quat(quat);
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

    // Debris is born moving, so it could escape the 1 Hz proximity scan and
    // leave the peer's mirror frozen at its spawn pose.
    mgr->phys_broadcast().mark_interesting(static_cast<u16>(se->ID));
}

static void broadcast_world_object_remove(u16 object_id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active() || !mgr->is_host()) return;

    // The peer releases only a local SE wearing this section.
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

    // A mirror, proxy or item wearing a colliding id must survive a stray remove.
    if (!xrr_is_world_object_se(se))
    {
        Msg("![xrRazom] WorldObjectRemove BLOCKED: local=%u sec=%s parent=%u — not a world object",
            local_id, se->s_name.c_str(), se->ID_Parent);
        return;
    }

    // This message cannot tell offline from destroy; a seed fixture's own a-life
    // runs its lifecycle, and its destroy arrives as STATIC_RELEASED.
    if (xrr_is_static_world_seed_se(se))
        return;

    // The peer has no xrServer destroy hook to drop this entity's phys-sync state.
    if (XrrNetManager* mgr = XrrNetManager::get())
        mgr->phys_broadcast().on_object_destroyed(local_id);

    xrr_release_entity(local_id);
}

// `visual` is a debris piece's destroyed_vis_name override; empty for a plain
// physic object, whose visual comes from its section.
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

    // Never saved on the peer: WORLD_OBJECT_SPAWN re-sends it whenever the host's
    // copy comes online, and a saved copy resurrects as an untracked ghost prop.
    if (CSE_ALifeObject* ao = smart_cast<CSE_ALifeObject*>(se))
        ao->m_flags.set(CSE_ALifeObject::flCanSave, FALSE);

    CSE_ALifeDynamicObject* dyn = smart_cast<CSE_ALifeDynamicObject*>(se);
    if (dyn && !dyn->m_bOnline)
    {
        alife->add_online(dyn, true);
        s_pending_fixups.push_back({ se->ID, pos, quat, Device.dwFrame });
    }
}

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

// Host-side hooks

void xrr_on_world_object_online(u16 object_id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active() || !mgr->is_host()) return;

    const CALifeSimulator* alife = ai().get_alife();
    if (!alife) return;

    CSE_Abstract* se = alife->objects().object(object_id, true);

    // A persistent fixture is the seed's: only it carries the CSE state packet (a
    // lamp's light data lives nowhere else) and the se_object blob.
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

    // Before the level-unload guard and the channel filter: the seed must forget
    // this id on every destroy path, or a recycled id inherits the suppression.
    xrr_world_seed_forget(object_id);

    // Level unload: no removes for the departing level's ids mid-transition.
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

    if (!g_pGameLevel) return;

    mgr->phys_broadcast().on_object_destroyed(object_id);

    const CALifeSimulator* alife = ai().get_alife();
    if (!alife) return;

    CSE_Abstract* se = alife->objects().object(object_id, true);
    if (!xrr_is_world_object_se(se)) return;

    broadcast_world_object_remove(object_id);
}

// Per-frame deferred transform fixup (peer-side)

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
            // r->pos is the pivot, so a BONE-space setter: SetGlTransformDynamic adds
            // mass_center itself. set_State and push_kinematic_snapshot take the
            // body COM and would land the shell off by mass_center.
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

void xrr_world_objects_tick()
{
    apply_pending_fixups();
}

// Peer-side handlers

void xrr_handle_world_object_spawn(XrrReader& rd)
{
    const u32 host_id = rd.r_u32();
    XrrStrView section = rd.r_str();
    XrrStrView visual  = rd.r_str();
    const Fvector     pos  = rd.r_vec3();
    const Fquaternion quat = rd.r_quat();
    const u32 lvid = rd.r_u32();
    const u16 gvid = rd.r_u16();
    if (!rd.good()) return;

    char sec_buf[128], vis_buf[256];
    xrr_copy_strview(sec_buf, section);
    xrr_copy_strview(vis_buf, visual);

    if (try_link_existing_world_object(host_id, sec_buf)) return;

    spawn_world_object(host_id, sec_buf, vis_buf, pos, quat, lvid, gvid);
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

    // Never release on a bare id: a remove with no section (the host's SE was
    // already gone) does nothing; join auth and the container reconcile clean up.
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

// Reset

void xrr_world_objects_clear()
{
    s_pending_fixups.clear();
}

void xrr_world_objects_reset_maps()
{
    s_pending_fixups.clear();
}

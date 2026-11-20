#include "stdafx.h"
#include "pch_script.h"
#include "xrr_world_objects.h"
#include "xrr_world_seed.h"
#include "xrr_world_rows.h"
#include "xrr_alife_teleport.h"
#include "xrr_mirror_map.h"
#include "xrr_entity_release.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_net_rpc.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_lifetime.h"
#include "../ai/xrr_ai_broadcast.h"
#include "Level.h"
#include "Actor.h"
#include "../xrEngine/CameraBase.h"
#include "level_graph.h"
#include "GameObject.h"
#include "PhysicsShellHolder.h"
#include "PHSkeleton.h"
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

bool xrr_is_world_object_se(CSE_Abstract* se)
{
    if (!se || se->ID_Parent != u16(-1)) return false;
    if (!smart_cast<CSE_PHSkeleton*>(se)) return false;
    if (smart_cast<CSE_ALifeItem*>(se)) return false;              // items have their own channel
    if (smart_cast<CSE_ALifeCreatureAbstract*>(se)) return false;
    if (smart_cast<CSE_ALifeHelicopter*>(se)) return false;        // rows + HELI_STATE; a wrecked hull is no prop
    return true;
}

// Deferred peer-side transform fixup
// The peer's add_online is asynchronous: the CGameObject appears next frame, so
// the host's transform is applied once the shell exists.

struct PendingObjectFixup
{
    u16     id;
    Fvector pos;
    Fquaternion quat;
    u32     frame;
};

struct PeerWorldObjectsLevelState
{
    xr_vector<PendingObjectFixup> pending_fixups;
};
static XrrPerLevel<PeerWorldObjectsLevelState> s_peer_level;

// Helpers

static void write_object_fields(XrrWriter& writer, CSE_Abstract* se)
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

    writer.w_u32(static_cast<u32>(se->ID));
    writer.w_str(se->s_name.c_str());
    CSE_Visual* vis = smart_cast<CSE_Visual*>(se);
    pcstr visual = vis ? vis->get_visual() : "";
    writer.w_str(visual ? visual : "");
    writer.w_vec3(live_pos);
    writer.w_quat(quat);
    writer.w_u32(lvid);
    writer.w_u16(gvid);

    // A live split copy: this seam runs before its UnsplitSingle, so the source's
    // front parked shell is still this copy's part.
    u16 source_id  = u16(-1);
    u16 split_bone = u16(-1);
    CSE_PHSkeleton* phs = smart_cast<CSE_PHSkeleton*>(se);
    if (phs && phs->_flags.test(CSE_PHSkeleton::flSpawnCopy) && phs->source_id != u16(-1))
    {
        source_id = phs->source_id;
        CPHSkeleton* src = g_pGameLevel ? smart_cast<CPHSkeleton*>(Level().Objects.net_Find(source_id)) : nullptr;
        if (src) split_bone = src->xrr_pending_split_bone();
    }
    writer.w_u16(source_id);
    writer.w_u16(split_bone);
}

static void broadcast_world_object_spawn(XrrHost& host, CSE_Abstract* se)
{
    XrrWriter writer;
    write_object_fields(writer, se);
    host.net.send_rpc_world(XrrMsgType::WORLD_OBJECT_SPAWN, writer.buf);

    // Debris is born moving, so it could escape the 1 Hz proximity scan and
    // leave the peer's mirror frozen at its spawn pose.
    host.net.phys_broadcast().mark_interesting(static_cast<u16>(se->ID));
}

static void broadcast_world_object_remove(XrrHost& host, u16 object_id, XrrReach reach)
{
    // The peer releases only a local SE wearing this section.
    pcstr section = "";
    if (const CALifeSimulator* alife = ai().get_alife())
        if (CSE_Abstract* se = alife->objects().object(object_id, true))
            section = se->s_name.c_str();

    XrrWriter writer;
    writer.w_u32(static_cast<u32>(object_id));
    writer.w_str(section);
    if (reach == XrrReach::World)
        host.net.send_rpc_world(XrrMsgType::WORLD_OBJECT_REMOVE, writer.buf);
    else
        host.net.send_rpc_all(XrrMsgType::WORLD_OBJECT_REMOVE, writer.buf);
}

static void release_local_object(u16 id)
{
    const CALifeSimulator* alife = ai().get_alife();
    if (!alife) return;

    CSE_Abstract* se = alife->objects().object(id, true);
    if (!se) return;

    // A mirror, proxy or item wearing a colliding id must survive a stray remove.
    if (!xrr_is_world_object_se(se))
    {
        Msg("![xrRazom] WorldObjectRemove BLOCKED: local=%u sec=%s parent=%u — not a world object",
            id, se->s_name.c_str(), se->ID_Parent);
        return;
    }

    // The peer has no xrServer destroy hook to drop this entity's phys-sync state.
    if (XrrNetManager* mgr = XrrNetManager::get())
        mgr->phys_broadcast().on_object_destroyed(id);

    xrr_release_entity(id);
}

// `visual` is a debris piece's destroyed_vis_name override; empty for a plain
// physic object, whose visual comes from its section.
static void spawn_world_object(u32 host_id, const char* section, const char* visual,
                                const Fvector& pos, const Fquaternion& quat,
                                u32 lvid, u16 gvid, u16 source_id, u16 split_bone)
{
    CALifeSimulator* alife = const_cast<CALifeSimulator*>(ai().get_alife());
    if (!alife) return;

    // Before the split: it mutates the source, which an unclaimed id would strand.
    const u16 id = host_id < 0xFFFFu ? static_cast<u16>(host_id) : u16(-1);
    if (xrr_claim_host_id(id, section, "world object", /*spawns_online=*/true) != XrrIdClaim::Claimed)
    {
        Msg("![xrRazom] WorldObject %u (%s) not claimed here — not spawned", host_id, section);
        return;
    }

    // A split copy claims the part its source parks here, exactly as the host's did;
    // spawned without one it would come up as the whole source.
    const bool split_copy = source_id != u16(-1);
    if (split_copy)
    {
        CPHSkeleton* src = g_pGameLevel ? smart_cast<CPHSkeleton*>(Level().Objects.net_Find(source_id)) : nullptr;
        if (!src || split_bone == u16(-1) || !src->xrr_split_at(split_bone))
        {
            Msg("![xrRazom] WorldObject split copy %u skipped: source %u has no part at bone %u",
                host_id, source_id, split_bone);
            return;
        }
    }

    CSE_Abstract* se = alife->spawn_item(section, pos, lvid, gvid, u16(-1), true, id);
    if (!se) return;

    if (visual && visual[0])
    {
        if (CSE_Visual* se_visual = smart_cast<CSE_Visual*>(se))
            se_visual->set_visual(visual);
    }

    if (split_copy)
    {
        if (CSE_PHSkeleton* phs = smart_cast<CSE_PHSkeleton*>(se))
        {
            phs->_flags.set(CSE_PHSkeleton::flSpawnCopy, TRUE);
            phs->source_id = source_id;
        }
    }

    // Never saved on the peer: WORLD_OBJECT_SPAWN re-sends it whenever the host's
    // copy comes online, and a saved copy squats an id the host recycles. Physics
    // classes read flNotSave (lamps read flCanSave); it must ride the spawn packet.
    if (CSE_ALifeObject* ao = smart_cast<CSE_ALifeObject*>(se))
        ao->m_flags.set(CSE_ALifeObject::flCanSave, FALSE);
    if (CSE_PHSkeleton* phs = smart_cast<CSE_PHSkeleton*>(se))
        phs->_flags.set(CSE_PHSkeleton::flNotSave, TRUE);

    CSE_ALifeDynamicObject* dyn = smart_cast<CSE_ALifeDynamicObject*>(se);
    if (dyn && !dyn->m_bOnline)
    {
        alife->add_online(dyn, true);
        // The wire pose is the source's pivot; a split part already stands where it broke off.
        if (!split_copy)
            s_peer_level->pending_fixups.push_back({ se->ID, pos, quat, Device.dwFrame });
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
    XrrHost* host = xrr_host();
    if (!host) return;

    const CALifeSimulator* alife = ai().get_alife();
    if (!alife) return;

    // Peers hold everything the rows carry; this is debris and unsaved props only.
    CSE_ALifeDynamicObject* se = alife->objects().object(object_id, true);
    if (!xrr_is_world_object_se(se) || xrr_rows_carry_root(se)) return;

    broadcast_world_object_spawn(*host, se);
}

void xrr_on_world_object_destroy(u16 object_id)
{
    XrrHost* host = xrr_host();
    if (!host) return;

    // Before the level-unload guard and the channel filter: the se_object send state must
    // forget this id on every destroy path, or a stale crc suppresses a recycled id's first mutation.
    xrr_world_seed_forget(object_id);

    // Level unload: no removes for the departing level's ids mid-transition.
    if (!g_pGameLevel) return;

    host->net.phys_broadcast().on_object_destroyed(object_id);

    const CALifeSimulator* alife = ai().get_alife();
    if (!alife) return;

    CSE_Abstract* se = alife->objects().object(object_id, true);
    if (!xrr_is_world_object_se(se)) return;

    broadcast_world_object_remove(*host, object_id, XrrReach::World);
}

void xrr_on_world_object_offline(u16 object_id)
{
    XrrHost* host = xrr_host();
    if (!host) return;

    if (!g_pGameLevel) return;

    host->net.phys_broadcast().on_object_destroyed(object_id);

    // ALIFE_TELEPORT moves the peers' copy. Released, it would come back as an unsaved
    // WORLD_OBJECT_SPAWN copy that the peer's next transition autosave drops.
    if (xrr_alife_teleport_moving(object_id)) return;

    const CALifeSimulator* alife = ai().get_alife();
    if (!alife) return;

    // A row-held copy stays on the peer, offline like the host's: only the class the
    // online edge announces is taken back here.
    CSE_ALifeDynamicObject* se = alife->objects().object(object_id, true);
    if (!xrr_is_world_object_se(se) || xrr_rows_carry_root(se)) return;

    broadcast_world_object_remove(*host, object_id, XrrReach::World);
}

// Per-frame deferred transform fixup (peer-side)

static void apply_pending_fixups()
{
    xr_vector<PendingObjectFixup>& fixups = s_peer_level->pending_fixups;
    if (fixups.empty()) return;
    const u32 now = Device.dwFrame;

    auto write = fixups.begin();
    for (auto read = fixups.begin(); read != fixups.end(); ++read)
    {
        if (now <= read->frame) { if (write != read) *write = std::move(*read); ++write; continue; }

        CObject* obj = Level().Objects.net_Find(read->id);
        CPhysicsShellHolder* psh = obj ? smart_cast<CGameObject*>(obj)->cast_physics_shell_holder() : nullptr;
        if (psh && psh->PPhysicsShell() && psh->PHGetSyncItemsNumber() > 0)
        {
            // The pos is the pivot, so a BONE-space setter: SetGlTransformDynamic adds
            // mass_center itself. set_State and push_kinematic_snapshot take the
            // body COM and would land the shell off by mass_center.
            Fmatrix xform;
            xform.mk_xform(read->quat, read->pos);
            psh->XFORM().set(xform);
            psh->PPhysicsShell()->SetGlTransformDynamic(xform);
            continue;
        }

        if (now - read->frame <= 60)
        {
            if (write != read) *write = std::move(*read);
            ++write;
        }
    }
    fixups.erase(write, fixups.end());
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
    const u16 source_id  = rd.r_u16();
    const u16 split_bone = rd.r_u16();
    if (!rd.good()) return;

    char sec_buf[128], vis_buf[256];
    xrr_copy_strview(sec_buf, section);
    xrr_copy_strview(vis_buf, visual);

    if (try_link_existing_world_object(host_id, sec_buf))
    {
        xrr_alife_teleport_heal(static_cast<u16>(host_id), gvid, lvid, pos);
        return;
    }

    spawn_world_object(host_id, sec_buf, vis_buf, pos, quat, lvid, gvid, source_id, split_bone);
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
    // already gone) does nothing.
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

// Debug

void xrr_goto_cmd(const char* args)
{
    CActor* actor = g_pGameLevel ? Actor() : nullptr;
    u32 id = 0;
    if (!actor || !args || sscanf(args, "%u", &id) != 1 || id >= 0xFFFF)
    {
        Msg("xrr_goto <object id> (in a level)");
        return;
    }
    if (!actor->g_Alive() || actor->Holder() || !ai().get_level_graph())
    {
        Msg("xrr_goto: the actor must be alive, on foot, on a level with an AI graph");
        return;
    }

    CObject* obj = Level().Objects.net_Find(static_cast<u16>(id));
    if (!obj)
    {
        const CALifeSimulator* alife = ai().get_alife();
        const CSE_Abstract* se = alife ? alife->objects().object(static_cast<u16>(id), true) : nullptr;
        if (se)
            Msg("xrr_goto: %u [%s] is not online here; stored at (%.1f,%.1f,%.1f) parent %u",
                id, se->s_name.c_str(), se->o_Position.x, se->o_Position.y, se->o_Position.z,
                u32(se->ID_Parent));
        else
            Msg("xrr_goto: no object %u here", id);
        return;
    }

    // 2 m short of the object on the actor's side, so the arrival cannot shove it, and
    // on the nav mesh: an object lost under the map would drop the actor into the void.
    const Fvector& pos = obj->Position();
    Fvector side;
    side.set(actor->Position().x - pos.x, 0.f, actor->Position().z - pos.z);
    if (side.magnitude() < EPS_L) side.set(1.f, 0.f, 0.f);
    side.normalize();
    Fvector at;
    at.mad(pos, side, 2.f);
    const CLevelGraph& graph = ai().level_graph();
    const u32 vid = graph.vertex(u32(-1), at);
    if (graph.valid_vertex_id(vid))
        at = graph.vertex_position(vid);
    at.y += 0.5f;

    Fmatrix xf = actor->XFORM();
    xf.c = at;
    actor->ForceTransform(xf);
    Fvector look;
    look.sub(pos, at);
    actor->cam_Active()->Set(-look.getH(), 0.f, 0.f);
    Msg("xrr_goto: %u [%s] at (%.1f,%.1f,%.1f); actor at (%.1f,%.1f,%.1f), %.1f m away, %.1f m above it",
        id, obj->cNameSect().c_str(), pos.x, pos.y, pos.z, at.x, at.y, at.z,
        at.distance_to_xz(pos), at.y - pos.y);
}

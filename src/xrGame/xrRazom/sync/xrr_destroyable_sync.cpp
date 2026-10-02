#include "stdafx.h"
#include "pch_script.h"
#include "xrr_destroyable_sync.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_net_rpc.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_hit_wire.h"
#include "../core/xrr_engine_bridge.h"
#include "Level.h"
#include "../../xrEngine/xr_object_list.h"
#include "Hit.h"
#include "GameObject.h"
#include "xrr_physics_sync.h"
#include "xrr_mirror_map.h"
#include "xrr_item_facts.h"
#include "xrr_entity_release.h"
#include "xrServer_Objects_ALife.h"

static xr_set<u16> s_destroyed_ids;

// A host explosion that arrived before the peer's copy of the object was up.
struct PendingExplosion : XrrDeferred
{
    shared_str section;   // the id can be re-minted inside the window
    u16        initiator;
    Fvector    pos;
    Fvector    normal;
};
static xr_vector<PendingExplosion> s_pending_explosions;
static constexpr u32 EXPLOSION_WAIT_FRAMES = 600;

void xrr_destroyed_add(u16 object_id)   { s_destroyed_ids.insert(object_id); }
bool xrr_is_destroyed(u16 object_id)    { return s_destroyed_ids.count(object_id) > 0; }
void xrr_destroyed_prune(u16 object_id) { s_destroyed_ids.erase(object_id); }

void xrr_destroyed_clear()
{
    s_destroyed_ids.clear();
    s_pending_explosions.clear();
}

static bool s_peer_explosion_in_progress = false;

bool xrr_is_peer_explosion() { return s_peer_explosion_in_progress; }

static void replay_explosion(CObject* obj, u16 initiator_id, const Fvector& pos,
                             const Fvector& normal)
{
    s_peer_explosion_in_progress = true;
    const bool ok = xrr_force_explode_object(obj, initiator_id, pos, normal);
    s_peer_explosion_in_progress = false;

    if (!ok)
        Msg("![xrRazom] EXPLOSIVE_EXPLODE: id %u is not CExplosive", obj->ID());
}

bool xrr_send_peer_destroyable_hit(u16 target_id, const SHit& hit)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || mgr->is_host() || !mgr->is_session_active()) return false;

    // From here on the hit is "handled": the caller suppresses its local damage
    // path in a peer session even when the forward below is dropped.
    if (!g_pGameLevel) return true;
    CObject* local_actor = Level().CurrentEntity();
    if (!local_actor || hit.who != local_actor) return true;

    XrrWriter w;
    w.w_u64(mgr->get_my_snetid());
    w.w_u16(target_id);   // host-canonical by adoption
    XrrHitWire::from(hit).write(w);

    mgr->send_to_host_reliable(XrrMsgType::PEER_DESTROYABLE_HIT, w.buf);
    return true;
}

void xrr_on_destroyable_destroyed(u16 object_id, const Fvector& hit_dir)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host()) return;

    // Recorded even with no peers: late joiners replay it.
    xrr_destroyed_add(object_id);

    if (!mgr->has_active_peers()) return;

    XrrWriter w;
    w.w_u16(object_id);
    w.w_vec3(hit_dir);
    mgr->send_rpc_all(XrrMsgType::DESTROYABLE_DESTROY, w.buf);
}

void xrr_on_explosive_exploded(u16 object_id, u16 initiator_id,
                               const Fvector& pos, const Fvector& normal)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host()) return;

    CObject* obj = g_pGameLevel ? Level().Objects.net_Find(object_id) : nullptr;
    if (!obj || !xrr_is_explosive_item(obj)) return;

    // Recorded even with no peers: late joiners replay it.
    xrr_destroyed_add(object_id);

    if (!mgr->has_active_peers()) return;

    xrr_mark_phys_explosion(pos, 10.f);

    XrrWriter w;
    w.w_u16(object_id);
    w.w_u16(initiator_id);
    w.w_vec3(pos);
    w.w_vec3(normal);
    mgr->send_rpc_all(XrrMsgType::EXPLOSIVE_EXPLODE, w.buf);
}

void xrr_handle_peer_destroyable_hit(XrrReader& rd)
{
    if (!g_pGameLevel) return;

    const u64 sender_netid = rd.r_u64();
    const u16 target_id    = rd.r_u16();
    const XrrHitWire wire  = XrrHitWire::read(rd);
    if (!rd.good()) return;

    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr) return;

    const u32 attacker_host_id = mgr->dummies().host_id(sender_netid);
    if (attacker_host_id == 0)
    {
        Msg("![xrRazom] PEER_DESTROYABLE_HIT: no proxy for peer %llu", sender_netid);
        return;
    }

    CGameObject* target = smart_cast<CGameObject*>(Level().Objects.net_Find(target_id));
    if (!target) return;

    // No CurrentEntity() fallback: it would credit the peer's hit to the host actor.
    CObject* attacker = Level().Objects.net_Find(static_cast<u16>(attacker_host_id));
    if (!attacker)
    {
        Msg("![xrRazom] PEER_DESTROYABLE_HIT: proxy %u not online — hit dropped", attacker_host_id);
        return;
    }

    SHit hit = wire.to_shit(attacker);
    target->Hit(&hit);
}

void xrr_handle_destroyable_destroy(XrrReader& rd)
{
    const u16     object_id = rd.r_u16();
    const Fvector hit_dir   = rd.r_vec3();

    if (!g_pGameLevel) return;
    xrr_destroyed_add(object_id);

    CObject* obj = xrr_resolve_host_id(object_id);
    if (!obj) return;

    if (xrr_force_destroy_object(obj, hit_dir)) return;
    if (xrr_force_break_object(obj)) return;
    if (xrr_force_kill_lamp(obj)) return;

    Msg("![xrRazom] DESTROYABLE_DESTROY: id %u is neither CDestroyablePhysicsObject, CBreakableObject nor CHangingLamp", object_id);
}

void xrr_handle_explosive_explode(XrrReader& rd)
{
    const u16 object_id    = rd.r_u16();
    const u16 initiator_id = rd.r_u16();
    const Fvector pos    = rd.r_vec3();
    const Fvector normal = rd.r_vec3();

    if (!g_pGameLevel) return;
    xrr_destroyed_add(object_id);

    CObject* obj = xrr_resolve_host_id(object_id);
    if (obj)
    {
        replay_explosion(obj, initiator_id, pos, normal);
        return;
    }

    // Online with no CObject is a copy being born; every peer copy of a host item is a
    // spawn_item mint. An offline all.spawn CSE is a distant barrel: dropped silently.
    CSE_Abstract*    se = xrr_server_entity(object_id);
    CSE_ALifeObject* ao = se ? smart_cast<CSE_ALifeObject*>(se) : nullptr;
    if (!ao || !(ao->m_bOnline || ao->m_tSpawnID == ALife::_SPAWN_ID(-1))) return;

    s_pending_explosions.push_back({ { object_id, Device.dwFrame,
                                       Device.dwFrame + EXPLOSION_WAIT_FRAMES },
                                     ao->s_name, initiator_id, pos, normal });
}

void xrr_tick_pending_explosions()
{
    if (s_pending_explosions.empty()) return;

    xrr_drain_deferred(s_pending_explosions, "EXPLOSIVE_EXPLODE(deferred)",
                       [](PendingExplosion& e, bool)
    {
        CObject* obj = xrr_resolve_host_id(e.id);
        if (!obj) return false;
        if (obj->cNameSect() != e.section)
        {
            Msg("![xrRazom] EXPLOSIVE_EXPLODE(deferred): id %u is now [%s], not [%s] — dropped",
                u32(e.id), obj->cNameSect().c_str(), e.section.c_str());
            return true;
        }
        replay_explosion(obj, e.initiator, e.pos, e.normal);
        return true;
    });
}

void xrr_send_join_destroyed_objects(HSteamNetConnection conn, u64 netid)
{
    if (s_destroyed_ids.empty()) return;

    XrrWriter w;
    w.w_u16(static_cast<u16>(s_destroyed_ids.size()));
    for (u16 id : s_destroyed_ids)
        w.w_u16(id);

    XrrRpcDispatcher::send_reliable(conn, XrrMsgType::JOIN_DESTROYED_OBJECTS, w.buf);
    Msg("[xrRazom] SyncJoinDestroyedObjects: %u entries -> peer %llu",
        static_cast<u32>(s_destroyed_ids.size()), netid);
}

void xrr_handle_join_destroyed_objects(XrrReader& rd)
{
    const u16 count = rd.r_u16();
    if (!g_pGameLevel) return;

    u16 applied = 0;
    for (u16 i = 0; i < count; ++i)
    {
        const u16 object_id = rd.r_u16();
        xrr_destroyed_add(object_id);

        CObject* obj = xrr_resolve_host_id(object_id);
        if (!obj) continue;

        Fvector up; up.set(0.f, 1.f, 0.f);
        if (xrr_force_destroy_object(obj, up) ||
            xrr_force_break_object(obj) ||
            xrr_hide_explosive_object(obj) ||
            xrr_force_kill_lamp(obj))
        {
            ++applied;
        }
    }

    Msg("[xrRazom] JOIN_DESTROYED_OBJECTS: %u/%u applied", applied, count);
}

#include "stdafx.h"
#include "pch_script.h"
#include "xrr_destroyable_sync.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_net_rpc.h"
#include "../net/xrr_dispatch_ctx.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_hit_wire.h"
#include "../core/xrr_engine_bridge.h"
#include "../core/xrr_lifetime.h"
#include "Level.h"
#include "../../xrEngine/xr_object_list.h"
#include "Hit.h"
#include "GameObject.h"
#include "Car.h"
#include "BreakableObject.h"
#include "HangingLamp.h"
#include "xrr_physics_sync.h"
#include "xrr_mirror_map.h"
#include "xrr_item_facts.h"
#include "xrr_entity_release.h"
#include "xrr_world_rows.h"
#include "xrServer_Objects_ALife.h"

struct DestroyableLevelState
{
    xr_set<u16> destroyed_ids;
};
static XrrPerLevel<DestroyableLevelState> s_level;

// A host explosion that arrived before the peer's copy of the object was up.
struct PendingExplosion : XrrDeferred
{
    shared_str section;   // the id can be re-minted inside the window
    u16        initiator;
    Fvector    pos;
    Fvector    normal;
};

struct PeerDestroyableLevelState
{
    xr_vector<PendingExplosion> pending_explosions;
};
static XrrPerLevel<PeerDestroyableLevelState> s_peer_level;
static constexpr u32 EXPLOSION_WAIT_FRAMES = 600;

void xrr_destroyed_add(u16 object_id)   { s_level->destroyed_ids.insert(object_id); }
void xrr_destroyed_prune(u16 object_id) { s_level->destroyed_ids.erase(object_id); }

static bool s_peer_explosion_in_progress = false;

bool xrr_is_peer_explosion() { return s_peer_explosion_in_progress; }

static void replay_explosion(CObject* obj, u16 initiator_id, const Fvector& pos,
                             const Fvector& normal)
{
    s_peer_explosion_in_progress = true;
    // CarExplode's own explode event is only queued; the synchronous replay below sets
    // flExploding first, so that event lands on OnEvent's guard, not as an unflagged blast.
    if (CCar* car = smart_cast<CCar*>(obj))
        car->xrr_explode();
    const bool ok = xrr_force_explode_object(obj, initiator_id, pos, normal);
    s_peer_explosion_in_progress = false;

    if (!ok)
        Msg("![xrRazom] EXPLOSIVE_EXPLODE: id %u is not CExplosive", obj->ID());
}

bool xrr_send_peer_destroyable_hit(u16 target_id, const SHit& hit)
{
    XrrPeer* peer = xrr_peer();
    if (!peer) return false;

    // From here on the hit is "handled": the caller suppresses its local damage
    // path in a peer session even when the forward below is dropped.
    if (!g_pGameLevel) return true;
    CObject* local_actor = Level().CurrentEntity();
    if (!local_actor) return true;
    // A car's collision strike names the car as hitter; only its driver's machine simulated the crash.
    CCar* crashed = hit.who && hit.who->ID() == target_id ? smart_cast<CCar*>(hit.who) : nullptr;
    if (hit.who != local_actor && !(crashed && xrr_local_actor_mans(crashed))) return true;

    XrrWriter writer;
    writer.w_u64(peer->net.get_my_snetid());
    writer.w_u16(target_id);   // host-canonical by adoption
    XrrHitWire::from(hit).write(writer);

    peer->net.send_to_host_reliable(XrrMsgType::PEER_DESTROYABLE_HIT, writer.buf);
    return true;
}

void xrr_on_destroyable_destroyed(u16 object_id, const Fvector& hit_dir)
{
    XrrHost* host = xrr_host();
    if (!host) return;

    // Recorded even with no peers: late joiners replay it.
    xrr_destroyed_add(object_id);

    if (!host->net.has_active_peers()) return;

    XrrWriter writer;
    writer.w_u16(object_id);
    writer.w_vec3(hit_dir);
    host->net.send_rpc_world(XrrMsgType::DESTROYABLE_DESTROY, writer.buf);
}

void xrr_on_explosive_exploded(u16 object_id, u16 initiator_id,
                               const Fvector& pos, const Fvector& normal)
{
    XrrHost* host = xrr_host();
    if (!host) return;

    CObject* obj = g_pGameLevel ? Level().Objects.net_Find(object_id) : nullptr;
    if (!obj || !(xrr_is_explosive_item(obj) || smart_cast<CCar*>(obj))) return;

    // Recorded even with no peers: late joiners replay it.
    xrr_destroyed_add(object_id);

    if (!host->net.has_active_peers()) return;

    xrr_mark_phys_explosion(pos, 10.f);

    XrrWriter writer;
    writer.w_u16(object_id);
    writer.w_u16(initiator_id);
    writer.w_vec3(pos);
    writer.w_vec3(normal);
    host->net.send_rpc_world(XrrMsgType::EXPLOSIVE_EXPLODE, writer.buf);
}

void xrr_handle_peer_destroyable_hit(XrrUp& up)
{
    if (!g_pGameLevel) return;

    XrrReader& rd = up.rd;
    const u64 sender_netid = rd.r_u64();
    const u16 target_id    = rd.r_u16();
    const XrrHitWire wire  = XrrHitWire::read(rd);
    if (!rd.good()) return;

    const u16 attacker_host_id = up.host.net.dummies().avatar_id(sender_netid);
    if (attacker_host_id == u16(-1))
    {
        Msg("![xrRazom] PEER_DESTROYABLE_HIT: no proxy for peer %llu", sender_netid);
        return;
    }

    CGameObject* target = smart_cast<CGameObject*>(Level().Objects.net_Find(target_id));
    if (!target) return;

    // No CurrentEntity() fallback: it would credit the peer's hit to the host actor.
    CObject* attacker = Level().Objects.net_Find(attacker_host_id);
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

    CObject* obj = xrr_net_find(object_id);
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

    CObject* obj = xrr_net_find(object_id);
    if (obj)
    {
        replay_explosion(obj, initiator_id, pos, normal);
        return;
    }

    // Online with no CObject is a copy being born; a runtime explosive keeps spawn id -1
    // (rows carry the host's). An offline all.spawn CSE is a distant barrel: dropped silently.
    CSE_Abstract*    se = xrr_server_entity(object_id);
    CSE_ALifeObject* ao = se ? smart_cast<CSE_ALifeObject*>(se) : nullptr;
    if (!ao || !(ao->m_bOnline || ao->m_tSpawnID == ALife::_SPAWN_ID(-1))) return;

    s_peer_level->pending_explosions.push_back({ { object_id, Device.dwFrame,
                                                   Device.dwFrame + EXPLOSION_WAIT_FRAMES },
                                                 ao->s_name, initiator_id, pos, normal });
}

void xrr_tick_pending_explosions()
{
    if (s_peer_level->pending_explosions.empty()) return;

    xrr_drain_deferred(s_peer_level->pending_explosions, "EXPLOSIVE_EXPLODE(deferred)",
                       [](PendingExplosion& explosion, bool)
    {
        CObject* obj = xrr_net_find(explosion.id);
        if (!obj) return false;
        if (obj->cNameSect() != explosion.section)
        {
            Msg("![xrRazom] EXPLOSIVE_EXPLODE(deferred): id %u is now [%s], not [%s] — dropped",
                u32(explosion.id), obj->cNameSect().c_str(), explosion.section.c_str());
            return true;
        }
        replay_explosion(obj, explosion.initiator, explosion.pos, explosion.normal);
        return true;
    });
}

void xrr_send_join_destroyed_objects(HSteamNetConnection conn, u64 netid)
{
    const xr_set<u16>& destroyed = s_level->destroyed_ids;
    if (destroyed.empty()) return;

    XrrWriter writer;
    writer.w_u16(static_cast<u16>(destroyed.size()));
    for (u16 id : destroyed)
        writer.w_u16(id);

    XrrRpcDispatcher::send_reliable(conn, XrrMsgType::JOIN_DESTROYED_OBJECTS, writer.buf);
    Msg("[xrRazom] SyncJoinDestroyedObjects: %u entries -> peer %llu",
        static_cast<u32>(destroyed.size()), netid);
}

// The xrr_force_* calls report a type match, not a change, so the state they would
// change is read first. A destroyed destroyable and a hidden explosive stop rendering.
static bool join_destroy_target_intact(CObject* obj)
{
    if (CCar* car = smart_cast<CCar*>(obj))                       return !car->b_exploded;
    if (CBreakableObject* bo = smart_cast<CBreakableObject*>(obj)) return !bo->PPhysicsShell();
    if (CHangingLamp* lamp = smart_cast<CHangingLamp*>(obj))       return lamp->IsAlive();
    return !!obj->getVisible();
}

void xrr_handle_join_destroyed_objects(XrrReader& rd)
{
    const u16 count = rd.r_u16();
    if (!g_pGameLevel) return;

    static constexpr u32 LINE_CAP = 32;
    u32 matched = 0, corrected = 0, unhandled = 0;
    for (u16 i = 0; i < count; ++i)
    {
        const u16 object_id = rd.r_u16();
        xrr_destroyed_add(object_id);

        CObject* obj = xrr_net_find(object_id);
        if (!obj) { ++matched; continue; }

        const bool intact = join_destroy_target_intact(obj);
        bool applied = true;
        Fvector up; up.set(0.f, 1.f, 0.f);
        // The host keeps a car until its explosion ends; replaying it hides and later
        // removes the joiner's hull the same way.
        if (smart_cast<CCar*>(obj))
            replay_explosion(obj, obj->ID(), obj->Position(), up);
        else
            applied = xrr_force_destroy_object(obj, up) ||
                      xrr_force_break_object(obj) ||
                      xrr_hide_explosive_object(obj) ||
                      xrr_force_kill_lamp(obj);

        // A class no handler takes: a recycled id now holds something else.
        if (!applied)
        {
            if (++unhandled <= LINE_CAP)
                Msg("![xrRazom][join-check] JOIN_DESTROYED_OBJECTS: id=%u [%s] no handler",
                    u32(object_id), obj->cNameSect().c_str());
            continue;
        }
        if (!intact) { ++matched; continue; }
        if (++corrected <= LINE_CAP)
            Msg("[xrRazom][join-check] JOIN_DESTROYED_OBJECTS: id=%u [%s] was intact",
                u32(object_id), obj->cNameSect().c_str());
    }

    Msg("[xrRazom][join-check] JOIN_DESTROYED_OBJECTS: matched=%u corrected=%u unhandled=%u cut=%d",
        matched, corrected, unhandled, xrr::worldrows::peer_built_from_rows() ? 1 : 0);
}

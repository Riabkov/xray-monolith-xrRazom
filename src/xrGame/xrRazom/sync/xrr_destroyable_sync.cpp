#include "stdafx.h"
#include "pch_script.h"
#include "xrr_destroyable_sync.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_net_rpc.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_engine_bridge.h"
#include "Level.h"
#include "../../xrEngine/xr_object_list.h"
#include "Hit.h"
#include "GameObject.h"
#include "xrr_physics_sync.h"
#include "xrr_mirror_map.h"  // xrr_resolve_host_id

// ── Destroyed-object tracking ───────────────────────────────────────────────

static xr_set<u16> s_destroyed_ids;

void xrr_destroyed_add(u16 object_id)   { s_destroyed_ids.insert(object_id); }
bool xrr_is_destroyed(u16 object_id)    { return s_destroyed_ids.count(object_id) > 0; }
void xrr_destroyed_clear()              { s_destroyed_ids.clear(); }
void xrr_destroyed_prune(u16 object_id) { s_destroyed_ids.erase(object_id); }

// ── Peer explosion flag ─────────────────────────────────────────────────────

static bool s_peer_explosion_in_progress = false;

bool xrr_is_peer_explosion() { return s_peer_explosion_in_progress; }

// ── Bridge: peer → host hit forward ─────────────────────────────────────────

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
    w.w_f32(hit.power);
    w.w_f32(hit.dir.x); w.w_f32(hit.dir.y); w.w_f32(hit.dir.z);
    w.w_u16(hit.boneID);
    w.w_u8(static_cast<u8>(hit.hit_type));
    w.w_f32(hit.impulse);

    mgr->send_to_host_reliable(XrrMsgType::PEER_DESTROYABLE_HIT, w.buf);
    return true;
}

// ── Bridge: host broadcasts destruction ─────────────────────────────────────

void xrr_on_destroyable_destroyed(u16 object_id, const Fvector& hit_dir)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host()) return;

    // Track session-wide regardless of peer presence so late-joiners receive
    // the full destroyed list via JOIN_DESTROYED_OBJECTS.
    xrr_destroyed_add(object_id);

    if (!mgr->has_active_peers()) return;

    XrrWriter w;
    w.w_u16(object_id);
    w.w_f32(hit_dir.x); w.w_f32(hit_dir.y); w.w_f32(hit_dir.z);
    mgr->send_rpc_all(XrrMsgType::DESTROYABLE_DESTROY, w.buf);
}

// ── Bridge: host broadcasts explosion ───────────────────────────────────────

void xrr_on_explosive_exploded(u16 object_id, u16 initiator_id,
                               const Fvector& pos, const Fvector& normal)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host()) return;

    CObject* obj = g_pGameLevel ? Level().Objects.net_Find(object_id) : nullptr;
    if (!obj || !xrr_is_explosive_item(obj)) return;

    // Track session-wide regardless of peer presence so late-joiners receive
    // the full destroyed list via JOIN_DESTROYED_OBJECTS.
    xrr_destroyed_add(object_id);

    if (!mgr->has_active_peers()) return;

    xrr_mark_phys_explosion(pos, 10.f);

    XrrWriter w;
    w.w_u16(object_id);
    w.w_u16(initiator_id);
    w.w_f32(pos.x); w.w_f32(pos.y); w.w_f32(pos.z);
    w.w_f32(normal.x); w.w_f32(normal.y); w.w_f32(normal.z);
    mgr->send_rpc_all(XrrMsgType::EXPLOSIVE_EXPLODE, w.buf);
}

// ── Host handler: PEER_DESTROYABLE_HIT ──────────────────────────────────────

void xrr_handle_peer_destroyable_hit(XrrReader& rd)
{
    if (!g_pGameLevel) return;

    const u64 sender_netid = rd.r_u64();
    const u16 target_id    = rd.r_u16();
    const float power      = rd.r_f32();
    Fvector dir;
    dir.x = rd.r_f32(); dir.y = rd.r_f32(); dir.z = rd.r_f32();
    const u16 bone_id      = rd.r_u16();
    const u8  hit_type_raw = rd.r_u8();
    const float impulse    = rd.r_f32();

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

    // No CurrentEntity() fallback: that misattributes the peer's hit to the
    // HOST actor (faction reprisals, kill stats). Offline proxy → drop the hit.
    CObject* attacker = Level().Objects.net_Find(static_cast<u16>(attacker_host_id));
    if (!attacker)
    {
        Msg("![xrRazom] PEER_DESTROYABLE_HIT: proxy %u not online — hit dropped", attacker_host_id);
        return;
    }

    Fvector bone_pos; bone_pos.set(0.f, 0.f, 0.f);
    SHit hit(power, dir, attacker, bone_id, bone_pos,
             impulse, static_cast<ALife::EHitType>(hit_type_raw),
             0.f, false);
    target->Hit(&hit);
}

// ── Peer handler: DESTROYABLE_DESTROY ───────────────────────────────────────

void xrr_handle_destroyable_destroy(XrrReader& rd)
{
    const u16 object_id = rd.r_u16();
    Fvector hit_dir;
    hit_dir.x = rd.r_f32(); hit_dir.y = rd.r_f32(); hit_dir.z = rd.r_f32();

    if (!g_pGameLevel) return;
    xrr_destroyed_add(object_id);

    CObject* obj = xrr_resolve_host_id(object_id);
    if (!obj) return;

    if (xrr_force_destroy_object(obj, hit_dir)) return;
    if (xrr_force_break_object(obj)) return;
    if (xrr_force_kill_lamp(obj)) return;

    Msg("![xrRazom] DESTROYABLE_DESTROY: id %u is neither CDestroyablePhysicsObject, CBreakableObject nor CHangingLamp", object_id);
}

// ── Peer handler: EXPLOSIVE_EXPLODE ─────────────────────────────────────────

void xrr_handle_explosive_explode(XrrReader& rd)
{
    const u16 object_id    = rd.r_u16();
    const u16 initiator_id = rd.r_u16();
    Fvector pos, normal;
    pos.x = rd.r_f32(); pos.y = rd.r_f32(); pos.z = rd.r_f32();
    normal.x = rd.r_f32(); normal.y = rd.r_f32(); normal.z = rd.r_f32();

    if (!g_pGameLevel) return;
    xrr_destroyed_add(object_id);

    CObject* obj = xrr_resolve_host_id(object_id);
    if (!obj) return;

    s_peer_explosion_in_progress = true;
    bool ok = xrr_force_explode_object(obj, initiator_id, pos, normal);
    s_peer_explosion_in_progress = false;

    if (!ok)
        Msg("![xrRazom] EXPLOSIVE_EXPLODE: id %u is not CExplosive", object_id);
}

// ── Join-time: host sends bulk ──────────────────────────────────────────────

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

// ── Join-time: peer receives bulk ───────────────────────────────────────────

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

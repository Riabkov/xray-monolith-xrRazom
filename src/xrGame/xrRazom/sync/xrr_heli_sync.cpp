#include "stdafx.h"
#include "pch_script.h"
#include "xrr_heli_sync.h"
#include "xrr_mirror_map.h"
#include "xrr_entity_release.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_net_rpc.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_engine_bridge.h"
#include "Level.h"
#include "GameObject.h"
#include "Hit.h"
#include "helicopter.h"
#include "ai_space.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "xrServer_Objects_ALife.h"   // CSE_ALifeHelicopter (startup_animation / engine_sound)
#include <cstring>

// ── Tuning ──────────────────────────────────────────────────────────────────

static constexpr u32 EMIT_PERIOD_MS  = 55;   // ~18 Hz host broadcast
static constexpr u32 INTERP_DELAY_MS = 100;  // peer renders this far behind real-time

// HELI_LIFECYCLE event codes (wire == xrr_heli_consume_lifecycle return; 0 = none).
static constexpr u8  HELI_EVT_DEATH   = 1;
static constexpr u8  HELI_EVT_EXPLODE = 2;

// ── Module state ────────────────────────────────────────────────────────────

// id → is_mirror, keyed by PEER-LOCAL id (the id the engine sees in net_Spawn /
// UpdateCL).  On a peer session every heli is a host-authoritative mirror.
static xr_hash_map<u16, bool> s_helis;

// Snapshot + pending-lifecycle maps are keyed by HOST (wire) id — that's what
// the host puts in HELI_STATE / HELI_LIFECYCLE. A mirror heli adopts the host's
// id at mint, so a local id IS the key.

// Peer-side snapshot buffer for kinematic interpolation: last two host poses per
// heli, lerp/slerp at (now - INTERP_DELAY_MS).  Mirrors XrrPhysBroadcast's
// kinematic-interp pattern but writes straight to the heli's XFORM (no shell).
struct HeliSnap
{
    u32         prev_ms;
    Fvector     prev_pos;
    Fquaternion prev_quat;
    u32         curr_ms;
    Fvector     curr_pos;
    Fquaternion curr_quat;
    bool        has_prev;
    // Latest combat/damage state (not interpolated — the mirror reads the most recent).
    bool        curr_has_enemy;
    Fvector     curr_enemy_pos;
    bool        curr_flaming;   // host's m_flame_started (damaged-and-smoking)
};
static xr_hash_map<u16, HeliSnap> s_snaps;

// id → pending host-authoritative lifecycle event (consumed by the engine mirror
// branch).
static xr_hash_map<u16, u8> s_pending;

static u32 s_emit_accum = 0;

// ── Bridge: registry (called from CHelicopter::net_Spawn / net_Destroy) ─────

// Build a HELI_SPAWN payload for host id `hid` from the live SE + object.  Returns
// false if the heli SE/object can't be resolved.  Host-only.
static bool build_heli_spawn(XrrWriter& w, u16 hid)
{
    const CALifeSimulator* alife = ai().get_alife();
    if (!alife) return false;
    CSE_Abstract* se = alife->objects().object(hid, true);
    CSE_ALifeHelicopter* heli_se = smart_cast<CSE_ALifeHelicopter*>(se);
    if (!heli_se) return false;

    CSE_ALifeDynamicObjectVisual* dyn = smart_cast<CSE_ALifeDynamicObjectVisual*>(se);
    const u32 lvid = dyn ? dyn->m_tNodeID  : 0;
    const u16 gvid = dyn ? dyn->m_tGraphID : 0;

    pcstr section = se->s_name.c_str();
    CSE_Visual* vis = smart_cast<CSE_Visual*>(se);
    pcstr visual = vis ? vis->get_visual() : "";

    // Pose from the live object (authoritative XFORM); fall back to o_Position.
    Fvector pos = se->o_Position;
    Fquaternion quat; quat.x = 0.f; quat.y = 0.f; quat.z = 0.f; quat.w = 1.f;
    if (g_pGameLevel)
    {
        if (CObject* obj = Level().Objects.net_Find(hid))
        {
            pos = obj->Position();
            quat.set(obj->XFORM());
        }
    }

    w.w_u16(hid);
    w.w_str(section);
    w.w_str(visual ? visual : "");
    w.w_str(heli_se->startup_animation.c_str());
    w.w_str(heli_se->engine_sound.c_str());
    w.w_f32(pos.x); w.w_f32(pos.y); w.w_f32(pos.z);
    w.w_f32(quat.x); w.w_f32(quat.y); w.w_f32(quat.z); w.w_f32(quat.w);
    w.w_u32(lvid);
    w.w_u16(gvid);
    return true;
}

void xrr_on_heli_spawn(CHelicopter* heli)
{
    if (!heli) return;
    const u16 id = static_cast<u16>(heli->ID());
    XrrNetManager* mgr = XrrNetManager::get();
    const bool is_mirror = mgr && mgr->is_session_active() && !mgr->is_host();
    s_helis[id] = is_mirror;

    // Host: tell connected peers to mint a mirror (no-op on the peer side if they
    // already have it).  Late joiners get this via xrr_send_join_helis.
    if (mgr && mgr->is_host() && mgr->has_active_peers())
    {
        XrrWriter w;
        if (build_heli_spawn(w, id))
            mgr->send_rpc_all(XrrMsgType::HELI_SPAWN, w.buf);
    }
}

void xrr_on_heli_destroy(u16 id)
{
    const bool had = s_helis.count(id) != 0;

    // Broadcast removal to peers before we forget the mapping (host only).
    XrrNetManager* mgr = XrrNetManager::get();
    if (had && mgr && mgr->is_host() && mgr->has_active_peers())
    {
        XrrWriter w;
        w.w_u16(id);   // on host, local id == wire/host id
        mgr->send_rpc_all(XrrMsgType::HELI_REMOVE, w.buf);
    }

    // All three maps share the same key.
    s_helis.erase(id);
    s_snaps.erase(id);
    s_pending.erase(id);
}

bool xrr_is_mirror_heli(u16 id)
{
    auto it = s_helis.find(id);
    return it != s_helis.end() && it->second;
}

// ── Bridge: peer mirror pose fetch (called from CHelicopter::UpdateCL) ──────

bool xrr_heli_get_mirror_state(u16 id, Fmatrix& out_xform,
                               bool& out_has_enemy, Fvector& out_enemy_pos,
                               bool& out_flaming)
{
    auto it = s_snaps.find(id);
    if (it == s_snaps.end()) return false;
    HeliSnap& s = it->second;

    // Combat / damage state is the latest (not interpolated).
    out_has_enemy = s.curr_has_enemy;
    out_enemy_pos = s.curr_enemy_pos;
    out_flaming   = s.curr_flaming;

    // Only one snapshot so far → snap to it (converges to host pose immediately
    // instead of freezing at the spawn pose).
    if (!s.has_prev)
    {
        out_xform.mk_xform(s.curr_quat, s.curr_pos);
        return true;
    }

    const u32 now_ms = Device.dwTimeGlobal;
    const u32 render_ms = (now_ms > INTERP_DELAY_MS) ? (now_ms - INTERP_DELAY_MS) : 0;

    float t;
    if (s.curr_ms <= s.prev_ms)        t = 1.f;
    else if (render_ms <= s.prev_ms)   t = 0.f;
    else if (render_ms >= s.curr_ms)   t = 1.f;   // extrapolation cap — hold at latest
    else t = float(render_ms - s.prev_ms) / float(s.curr_ms - s.prev_ms);

    Fvector pos;
    pos.lerp(s.prev_pos, s.curr_pos, t);
    Fquaternion quat;
    quat.slerp(s.prev_quat, s.curr_quat, t);

    out_xform.mk_xform(quat, pos);
    return true;
}

// ── Bridge: peer mirror lifecycle consume (called from CHelicopter::UpdateCL) ──

u8 xrr_heli_consume_lifecycle(u16 id)
{
    auto it = s_pending.find(id);
    if (it == s_pending.end()) return 0;
    const u8 evt = it->second;
    s_pending.erase(it);
    return evt;
}

// ── Bridge: peer → host hit forward (called from CHelicopter::Hit) ──────────

void xrr_send_peer_heli_hit(u16 id, const SHit& hit)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || mgr->is_host() || !mgr->is_session_active()) return;

    if (!g_pGameLevel) return;
    CObject* local_actor = Level().CurrentEntity();
    if (!local_actor || hit.who != local_actor) return;  // only the local actor's hits

    XrrWriter w;
    w.w_u64(mgr->get_my_snetid());
    w.w_u16(id);                                  // host-canonical by adoption
    w.w_f32(hit.power);
    w.w_f32(hit.dir.x); w.w_f32(hit.dir.y); w.w_f32(hit.dir.z);
    w.w_u16(hit.boneID);
    w.w_u8(static_cast<u8>(hit.hit_type));
    w.w_f32(hit.impulse);

    mgr->send_to_host_reliable(XrrMsgType::PEER_HELI_HIT, w.buf);
}

// ── Bridge: host lifecycle broadcast (called from CHelicopter::Die/Explode) ──

void xrr_on_heli_death(CHelicopter* heli, const Fvector& lin_vel, const Fvector& ang_vel)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !heli || !mgr->is_host() || !mgr->has_active_peers()) return;

    XrrWriter w;
    w.w_u16(static_cast<u16>(heli->ID()));
    w.w_u8(HELI_EVT_DEATH);
    w.w_f32(lin_vel.x); w.w_f32(lin_vel.y); w.w_f32(lin_vel.z);
    w.w_f32(ang_vel.x); w.w_f32(ang_vel.y); w.w_f32(ang_vel.z);
    mgr->send_rpc_all(XrrMsgType::HELI_LIFECYCLE, w.buf);
}

void xrr_on_heli_explode(CHelicopter* heli)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !heli || !mgr->is_host() || !mgr->has_active_peers()) return;

    XrrWriter w;
    w.w_u16(static_cast<u16>(heli->ID()));
    w.w_u8(HELI_EVT_EXPLODE);
    mgr->send_rpc_all(XrrMsgType::HELI_LIFECYCLE, w.buf);
}

// ── Host per-tick broadcast ─────────────────────────────────────────────────

void xrr_heli_host_tick(u32 dt_ms, XrrNetManager* mgr)
{
    if (!mgr || !mgr->is_host() || !mgr->has_active_peers()) return;

    s_emit_accum += dt_ms;
    if (s_emit_accum < EMIT_PERIOD_MS) return;
    s_emit_accum -= EMIT_PERIOD_MS;

    if (!g_pGameLevel || s_helis.empty()) return;

    XrrWriter w;
    u16 count = 0;
    const size_t count_off = w.buf.size();
    w.w_u16(0);  // placeholder

    for (auto& kv : s_helis)
    {
        if (kv.second) continue;  // mirror — host owns none, defensive
        CObject* obj = Level().Objects.net_Find(kv.first);
        CHelicopter* h = smart_cast<CHelicopter*>(obj);
        if (!h) continue;

        const Fmatrix& xf = h->XFORM();
        Fquaternion q;
        q.set(xf);
        const bool dead      = (h->state() == CHelicopter::eDead);
        const bool has_enemy = !dead && h->isOnAttack();
        const bool flaming   = h->m_flame_started;
        const u8   flags      = (dead ? 0x1u : 0u) | (has_enemy ? 0x2u : 0u) | (flaming ? 0x4u : 0u);

        w.w_u16(kv.first);
        w.w_f32(xf.c.x); w.w_f32(xf.c.y); w.w_f32(xf.c.z);
        w.w_f32(q.x); w.w_f32(q.y); w.w_f32(q.z); w.w_f32(q.w);
        w.w_u8(flags);
        if (has_enemy)
        {
            const Fvector& ep = h->GetEnemyPos();
            w.w_f32(ep.x); w.w_f32(ep.y); w.w_f32(ep.z);
        }
        ++count;
    }

    if (count == 0) return;
    memcpy(w.buf.data() + count_off, &count, 2);
    mgr->send_rpc_all_unreliable(XrrMsgType::HELI_STATE, w.buf);
}

// ── Peer handlers ───────────────────────────────────────────────────────────

void xrr_handle_heli_state(XrrReader& rd)
{
    const u16 count = rd.r_u16();
    if (!rd.good()) return;

    const u32 now = Device.dwTimeGlobal;
    for (u16 i = 0; i < count && rd.good(); ++i)
    {
        const u16 id = rd.r_u16();
        Fvector pos;
        pos.x = rd.r_f32(); pos.y = rd.r_f32(); pos.z = rd.r_f32();
        Fquaternion quat;
        quat.x = rd.r_f32(); quat.y = rd.r_f32(); quat.z = rd.r_f32(); quat.w = rd.r_f32();
        const u8 flags = rd.r_u8();  // bit0 = dead (informational), bit1 = has_enemy, bit2 = flaming
        const bool has_enemy = (flags & 0x2) != 0;
        const bool flaming   = (flags & 0x4) != 0;
        Fvector epos; epos.set(0.f, 0.f, 0.f);
        if (has_enemy)
        {
            epos.x = rd.r_f32(); epos.y = rd.r_f32(); epos.z = rd.r_f32();
        }
        if (!rd.good()) break;

        HeliSnap& s = s_snaps[id];
        s.prev_ms   = s.curr_ms;
        s.prev_pos  = s.curr_pos;
        s.prev_quat = s.curr_quat;
        s.curr_ms   = now;
        s.curr_pos  = pos;
        s.curr_quat = quat;
        s.curr_has_enemy = has_enemy;
        s.curr_enemy_pos = epos;
        s.curr_flaming   = flaming;
        if (!s.has_prev && s.prev_ms != 0)
            s.has_prev = true;
    }
}

void xrr_handle_heli_lifecycle(XrrReader& rd)
{
    const u16 id  = rd.r_u16();
    const u8  evt = rd.r_u8();
    if (evt == HELI_EVT_DEATH)
    {
        // Ragdoll velocity seed — informational; peer keeps using the streamed
        // transform (host streams its ragdoll pose).  Read to keep the cursor
        // aligned; discard.
        for (int k = 0; k < 6; ++k) rd.r_f32();
    }
    if (!rd.good()) return;
    s_pending[id] = evt;
}

void xrr_handle_peer_heli_hit(XrrReader& rd)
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
    if (!rd.good()) return;

    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr) return;

    const u32 attacker_host_id = mgr->dummies().host_id(sender_netid);
    if (attacker_host_id == 0)
    {
        Msg("![xrRazom] PEER_HELI_HIT: no proxy for peer %llu", sender_netid);
        return;
    }

    CHelicopter* target = smart_cast<CHelicopter*>(Level().Objects.net_Find(target_id));
    if (!target) return;

    // No CurrentEntity() fallback: that misattributes the peer's hit to the
    // HOST actor (faction reprisals, kill stats). Offline proxy → drop the hit.
    CObject* attacker = Level().Objects.net_Find(static_cast<u16>(attacker_host_id));
    if (!attacker)
    {
        Msg("![xrRazom] PEER_HELI_HIT: proxy %u not online — hit dropped", attacker_host_id);
        return;
    }

    Fvector bone_pos; bone_pos.set(0.f, 0.f, 0.f);
    SHit hit(power, dir, attacker, bone_id, bone_pos,
             impulse, static_cast<ALife::EHitType>(hit_type_raw),
             0.f, false);
    target->Hit(&hit);
}

// ── Peer mint / release (host-only helis) ───────────────────────────────────

void xrr_handle_heli_spawn(XrrReader& rd)
{
    const u16 host_id = rd.r_u16();
    XrrStrView section_v = rd.r_str();
    XrrStrView visual_v  = rd.r_str();
    XrrStrView anim_v    = rd.r_str();
    XrrStrView snd_v     = rd.r_str();
    Fvector pos; pos.x = rd.r_f32(); pos.y = rd.r_f32(); pos.z = rd.r_f32();
    Fquaternion quat;
    quat.x = rd.r_f32(); quat.y = rd.r_f32(); quat.z = rd.r_f32(); quat.w = rd.r_f32();
    const u32 lvid = rd.r_u32();
    const u16 gvid = rd.r_u16();
    if (!rd.good() || !g_pGameLevel) return;

    // Already present? Static all.spawn helis and previously-minted mirrors both
    // live at the host's id, so net_Find alone looks sufficient — but a mirror
    // minted moments ago may still be waiting for its CObject, which net_Find
    // would report as absent, minting a second time; check the alife registry too.
    if (Level().Objects.net_Find(host_id)) return;
    if (const CALifeSimulator* al = ai().get_alife())
        if (al->objects().object(host_id, true)) return;

    char section[128], visual[256], anim[128], snd[128];
    xrr_copy_strview(section, section_v);
    xrr_copy_strview(visual,  visual_v);
    xrr_copy_strview(anim,    anim_v);
    xrr_copy_strview(snd,     snd_v);

    CALifeSimulator* alife = const_cast<CALifeSimulator*>(ai().get_alife());
    if (!alife) return;

    const u16 adopt = xrr_adopt_host_id(host_id, section);
    CSE_Abstract* se = alife->spawn_item(section, pos, lvid, gvid, u16(-1), true, adopt);
    if (!se) { Msg("![xrRazom][heli] mint failed: spawn_item(%s) returned null", section); return; }

    // Host-authoritative mirror — never serialize into the peer's local save
    // (matches mirror/proxy/world-object/stash/ground-item flCanSave policy):
    // a saved copy resurrects as an untracked ghost heli next to the host's
    // re-mint on the next entry. Cleared after spawn_item so the
    // create() path never sees FALSE; no live m_server_flags consumer exists
    // for helis (unlike grenades), so no cache repair is needed.
    if (CSE_ALifeObject* ao = smart_cast<CSE_ALifeObject*>(se))
        ao->m_flags.set(CSE_ALifeObject::flCanSave, FALSE);

    if (CSE_Visual* v = smart_cast<CSE_Visual*>(se))
        if (visual[0]) v->set_visual(visual);

    // Set the runtime fields a bare section spawn leaves empty — the exact reason
    // the world-objects auth gate skips helis.  Sourced from the host's SE so the
    // mirror's net_Spawn (PlayCycle(startup_animation), engine sound) matches host.
    if (CSE_ALifeHelicopter* h = smart_cast<CSE_ALifeHelicopter*>(se))
    {
        h->startup_animation = anim;
        h->engine_sound      = snd;
    }

    // Seed an initial snapshot (host-keyed) so the mirror renders at the right
    // pose on its first UpdateCL, before the HELI_STATE stream catches up.
    HeliSnap& s = s_snaps[host_id];
    s.curr_ms = Device.dwTimeGlobal;
    s.curr_pos = pos; s.curr_quat = quat;
    s.curr_has_enemy = false;
    s.curr_enemy_pos.set(0.f, 0.f, 0.f);
    s.curr_flaming = false;
    s.has_prev = false;

    CSE_ALifeDynamicObject* dyn = smart_cast<CSE_ALifeDynamicObject*>(se);
    if (dyn && !dyn->m_bOnline)
        alife->add_online(dyn, true);
}

void xrr_handle_heli_remove(XrrReader& rd)
{
    const u16 host_id = rd.r_u16();
    if (!rd.good() || !g_pGameLevel) return;

    // online → GE_DESTROY, offline → release (guard so an id with no CSE doesn't
    // fall through to the orphan force-destroy of an unrelated object).
    if (const CALifeSimulator* alife = ai().get_alife())
    {
        if (alife->objects().object(host_id, true))
            xrr_release_entity(host_id);
    }

    // Drop host-keyed state here rather than waiting for the GE_DESTROY-driven
    // net_Destroy. s_helis[id] is cleaned by that net_Destroy.
    s_snaps.erase(host_id);
    s_pending.erase(host_id);
}

// ── Join-bulk (host → joining peer) ──────────────────────────────────────────

void xrr_send_join_helis(HSteamNetConnection conn, u64 /*netid*/)
{
    for (auto& kv : s_helis)
    {
        if (kv.second) continue;  // mirror entry — host owns none
        XrrWriter w;
        if (build_heli_spawn(w, kv.first))
            XrrRpcDispatcher::send_reliable(conn, XrrMsgType::HELI_SPAWN, w.buf);
    }
}

// ── Teardown ────────────────────────────────────────────────────────────────

void xrr_heli_sync_reset()
{
    s_helis.clear();
    s_snaps.clear();
    s_pending.clear();
    s_emit_accum = 0;
}

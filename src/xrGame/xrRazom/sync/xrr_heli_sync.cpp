#include "stdafx.h"
#include "pch_script.h"
#include "xrr_heli_sync.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_net_rpc.h"
#include "../net/xrr_host_clock.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_hit_wire.h"
#include "../core/xrr_engine_bridge.h"
#include "Level.h"
#include "GameObject.h"
#include "Hit.h"
#include "helicopter.h"
#include <cstring>

static constexpr u32 EMIT_PERIOD_MS  = 55;   // ~18 Hz host broadcast
static constexpr u32 INTERP_DELAY_MS = 100;  // peer renders this far behind real-time

// Pending lifecycle codes, as xrr_heli_consume_lifecycle returns them (0 = none).
// DEATH comes from HELI_STATE's dead bit; EXPLODE is the HELI_LIFECYCLE edge.
static constexpr u8  HELI_EVT_DEATH   = 1;
static constexpr u8  HELI_EVT_EXPLODE = 2;

// Helis with a live client object here; the host streams the ones it owns.
static xr_set<u16> s_helis;

struct HeliSnap
{
    u32         prev_ms;
    Fvector     prev_pos;
    Fquaternion prev_quat;
    u32         curr_ms;
    Fvector     curr_pos;
    Fquaternion curr_quat;
    bool        has_prev;
    // Combat/damage state: latest only, not interpolated.
    bool        curr_has_enemy;
    Fvector     curr_enemy_pos;
    bool        curr_flaming;   // host's m_flame_started (damaged-and-smoking)
    bool        curr_dead;
};
static xr_hash_map<u16, HeliSnap> s_snaps;

// id → pending HELI_EVT_*.
static xr_hash_map<u16, u8> s_pending;

static u32 s_emit_accum = 0;

// Host stamp of the newest HELI_STATE accepted; the stream is unreliable and can reorder.
static u32  s_last_state_ms = 0;
static bool s_have_state_ms = false;

// Engine bridge

void xrr_on_heli_spawn(CHelicopter* heli)
{
    if (!heli) return;
    const u16 id = static_cast<u16>(heli->ID());
    s_helis.insert(id);
    // A recycled id must not inherit the last heli's dead bit or edge.
    if (xrr_is_peer_session())
        xrr_heli_forget(id);
}

void xrr_on_heli_destroy(u16 id)
{
    s_helis.erase(id);
    xrr_heli_forget(id);
}

bool xrr_heli_get_mirror_state(u16 id, Fmatrix& out_xform,
                               bool& out_has_enemy, Fvector& out_enemy_pos,
                               bool& out_flaming)
{
    auto it = s_snaps.find(id);
    if (it == s_snaps.end()) return false;
    HeliSnap& s = it->second;

    out_has_enemy = s.curr_has_enemy;
    out_enemy_pos = s.curr_enemy_pos;
    out_flaming   = s.curr_flaming;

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

u8 xrr_heli_consume_lifecycle(u16 id)
{
    auto it = s_pending.find(id);
    if (it == s_pending.end()) return 0;
    const u8 evt = it->second;
    s_pending.erase(it);
    return evt;
}

void xrr_send_peer_heli_hit(u16 id, const SHit& hit)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || mgr->is_host() || !mgr->is_session_active()) return;

    if (!g_pGameLevel) return;
    CObject* local_actor = Level().CurrentEntity();
    if (!local_actor || hit.who != local_actor) return;  // only the local actor's hits

    XrrWriter w;
    w.w_u64(mgr->get_my_snetid());
    w.w_u16(id);
    XrrHitWire::from(hit).write(w);

    mgr->send_to_host_reliable(XrrMsgType::PEER_HELI_HIT, w.buf);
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

// Network

void xrr_heli_host_tick(u32 dt_ms, XrrNetManager* mgr)
{
    if (!mgr || !mgr->is_host() || !mgr->has_active_peers()) return;

    s_emit_accum += dt_ms;
    if (s_emit_accum < EMIT_PERIOD_MS) return;
    s_emit_accum -= EMIT_PERIOD_MS;

    if (!g_pGameLevel || s_helis.empty()) return;

    XrrWriter w;
    w.w_u32(Device.dwTimeGlobal);
    u16 count = 0;
    const size_t count_off = w.buf.size();
    w.w_u16(0);  // placeholder

    for (u16 id : s_helis)
    {
        CObject* obj = Level().Objects.net_Find(id);
        CHelicopter* h = smart_cast<CHelicopter*>(obj);
        if (!h) continue;

        const Fmatrix& xf = h->XFORM();
        Fquaternion q;
        q.set(xf);
        const bool dead      = (h->state() == CHelicopter::eDead);
        const bool has_enemy = !dead && h->isOnAttack();
        const bool flaming   = h->m_flame_started;
        const u8   flags      = (dead ? 0x1u : 0u) | (has_enemy ? 0x2u : 0u) | (flaming ? 0x4u : 0u);

        w.w_u16(id);
        w.w_vec3(xf.c);
        w.w_quat(q);
        w.w_u8(flags);
        if (has_enemy)
            w.w_vec3(h->GetEnemyPos());
        ++count;
    }

    if (count == 0) return;
    memcpy(w.buf.data() + count_off, &count, 2);
    mgr->send_rpc_all_unreliable(XrrMsgType::HELI_STATE, w.buf);
}

void xrr_handle_heli_state(XrrReader& rd)
{
    const u32 host_ms = rd.r_u32();
    const u16 count   = rd.r_u16();
    if (!rd.good()) return;
    if (s_have_state_ms && xrr_ms_diff(host_ms, s_last_state_ms) <= 0) return;
    s_last_state_ms = host_ms;
    s_have_state_ms = true;

    const u32 now = Device.dwTimeGlobal;
    for (u16 i = 0; i < count && rd.good(); ++i)
    {
        const u16         id   = rd.r_u16();
        const Fvector     pos  = rd.r_vec3();
        const Fquaternion quat = rd.r_quat();
        const u8 flags = rd.r_u8();  // bit0 = dead, bit1 = has_enemy, bit2 = flaming
        const bool dead      = (flags & 0x1) != 0;
        const bool has_enemy = (flags & 0x2) != 0;
        const bool flaming   = (flags & 0x4) != 0;
        Fvector epos; epos.set(0.f, 0.f, 0.f);
        if (has_enemy)
            epos = rd.r_vec3();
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

        // A state, not an edge: a joiner learns of a dead hull from the stream alone.
        // A pending EXPLODE outranks it.
        if (dead && !s.curr_dead)
            s_pending.emplace(id, HELI_EVT_DEATH);
        s.curr_dead = dead;
    }
}

void xrr_handle_heli_lifecycle(XrrReader& rd)
{
    const u16 id  = rd.r_u16();
    const u8  evt = rd.r_u8();
    if (!rd.good() || evt != HELI_EVT_EXPLODE) return;
    s_pending[id] = evt;
}

void xrr_handle_peer_heli_hit(XrrReader& rd)
{
    if (!g_pGameLevel) return;

    const u64 sender_netid = rd.r_u64();
    const u16 target_id    = rd.r_u16();
    const XrrHitWire wire  = XrrHitWire::read(rd);
    if (!rd.good()) return;

    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr) return;

    const u16 attacker_host_id = mgr->dummies().avatar_id(sender_netid);
    if (attacker_host_id == u16(-1))
    {
        Msg("![xrRazom] PEER_HELI_HIT: no proxy for peer %llu", sender_netid);
        return;
    }

    CHelicopter* target = smart_cast<CHelicopter*>(Level().Objects.net_Find(target_id));
    if (!target) return;

    // No CurrentEntity() fallback: it would misattribute the hit to the HOST actor.
    CObject* attacker = Level().Objects.net_Find(attacker_host_id);
    if (!attacker)
    {
        Msg("![xrRazom] PEER_HELI_HIT: proxy %u not online — hit dropped", attacker_host_id);
        return;
    }

    SHit hit = wire.to_shit(attacker);
    target->Hit(&hit);
}

void xrr_heli_forget(u16 id)
{
    s_snaps.erase(id);
    s_pending.erase(id);
}

void xrr_heli_sync_reset()
{
    s_helis.clear();
    s_snaps.clear();
    s_pending.clear();
    s_emit_accum = 0;
    s_last_state_ms = 0;
    s_have_state_ms = false;
}

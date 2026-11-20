#include "stdafx.h"
#include "pch_script.h"
#include "xrr_heli_sync.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_net_rpc.h"
#include "../net/xrr_dispatch_ctx.h"
#include "../net/xrr_host_clock.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_hit_wire.h"
#include "../core/xrr_engine_bridge.h"
#include "../core/xrr_lifetime.h"
#include "Level.h"
#include "GameObject.h"
#include "Hit.h"
#include "helicopter.h"
#include "../../xrphysics/PhysicsShell.h"
#include "../Include/xrRender/Kinematics.h"
#include <cstring>

static constexpr u32 EMIT_PERIOD_MS  = 55;   // ~18 Hz host broadcast
static constexpr u32 INTERP_DELAY_MS = 100;  // peer renders this far behind real-time

// Pending lifecycle codes, as xrr_heli_consume_lifecycle returns them (0 = none).
// DEATH comes from HELI_STATE's dead bit; EXPLODE is the HELI_LIFECYCLE edge.
static constexpr u8  HELI_EVT_DEATH   = 1;
static constexpr u8  HELI_EVT_EXPLODE = 2;

struct HeliLevelState
{
    // Helis with a live client object here; the host streams the ones it owns.
    xr_set<u16> helis;
};
static XrrPerLevel<HeliLevelState> s_level;

struct HostHeliLevelState
{
    u32 emit_accum = 0;
};
static XrrPerLevel<HostHeliLevelState> s_host_level;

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

struct PeerHeliLevelState
{
    xr_hash_map<u16, HeliSnap> snaps;
    xr_hash_map<u16, u8> pending;   // id → pending HELI_EVT_*
    // Host stamp of the newest HELI_STATE accepted; the stream is unreliable and can reorder.
    u32  last_state_ms = 0;
    bool have_state_ms = false;
};
static XrrPerLevel<PeerHeliLevelState> s_peer_level;

// Engine bridge

void xrr_on_heli_spawn(CHelicopter* heli)
{
    if (!heli) return;
    const u16 id = static_cast<u16>(heli->ID());
    s_level->helis.insert(id);
    // A recycled id must not inherit the last heli's dead bit or edge.
    if (xrr_peer())
        xrr_heli_forget(id);
}

void xrr_on_heli_destroy(u16 id)
{
    s_level->helis.erase(id);
    xrr_heli_forget(id);
}

bool xrr_heli_get_mirror_state(u16 id, Fmatrix& out_xform,
                               bool& out_has_enemy, Fvector& out_enemy_pos,
                               bool& out_flaming)
{
    auto it = s_peer_level->snaps.find(id);
    if (it == s_peer_level->snaps.end()) return false;
    HeliSnap& snap = it->second;

    out_has_enemy = snap.curr_has_enemy;
    out_enemy_pos = snap.curr_enemy_pos;
    out_flaming   = snap.curr_flaming;

    if (!snap.has_prev)
    {
        out_xform.mk_xform(snap.curr_quat, snap.curr_pos);
        return true;
    }

    const u32 now_ms = Device.dwTimeGlobal;
    const u32 render_ms = (now_ms > INTERP_DELAY_MS) ? (now_ms - INTERP_DELAY_MS) : 0;

    float fraction;
    if (snap.curr_ms <= snap.prev_ms)        fraction = 1.f;
    else if (render_ms <= snap.prev_ms)   fraction = 0.f;
    else if (render_ms >= snap.curr_ms)   fraction = 1.f;   // extrapolation cap — hold at latest
    else fraction = float(render_ms - snap.prev_ms) / float(snap.curr_ms - snap.prev_ms);

    Fvector pos;
    pos.lerp(snap.prev_pos, snap.curr_pos, fraction);
    Fquaternion quat;
    quat.slerp(snap.prev_quat, snap.curr_quat, fraction);

    out_xform.mk_xform(quat, pos);
    return true;
}

u8 xrr_heli_consume_lifecycle(u16 id)
{
    xr_hash_map<u16, u8>& pending = s_peer_level->pending;
    auto it = pending.find(id);
    if (it == pending.end()) return 0;
    const u8 evt = it->second;
    pending.erase(it);
    return evt;
}

void xrr_send_peer_heli_hit(u16 id, const SHit& hit)
{
    XrrPeer* peer = xrr_peer();
    if (!peer) return;

    if (!g_pGameLevel) return;
    CObject* local_actor = Level().CurrentEntity();
    if (!local_actor || hit.who != local_actor) return;  // only the local actor's hits

    XrrWriter writer;
    writer.w_u64(peer->net.get_my_snetid());
    writer.w_u16(id);
    XrrHitWire::from(hit).write(writer);

    peer->net.send_to_host_reliable(XrrMsgType::PEER_HELI_HIT, writer.buf);
}

void xrr_on_heli_explode(CHelicopter* heli)
{
    XrrHost* host = xrr_host();
    if (!host || !heli || !host->net.has_active_peers()) return;

    XrrWriter writer;
    writer.w_u16(static_cast<u16>(heli->ID()));
    writer.w_u8(HELI_EVT_EXPLODE);
    host->net.send_rpc_all(XrrMsgType::HELI_LIFECYCLE, writer.buf);
}

void xrr_heli_mirror_update_cl(CHelicopter* heli)
{
    const u8 evt = xrr_heli_consume_lifecycle(heli->ID());
    if (evt == 2 /*explode*/)
    {
        heli->m_mirror_explode = true;
        heli->ExplodeHelicopter();
        heli->m_mirror_explode = false;
        return;   // object is transitioning to wreckage — stop touching it
    }
    if (evt == 1 /*death*/)
        heli->MirrorVisualDeath();

    Fmatrix xform;
    bool has_enemy = false, flaming = false;
    Fvector enemy_pos;
    if (xrr_heli_get_mirror_state(heli->ID(), xform, has_enemy, enemy_pos, flaming))
        heli->XFORM().set(xform);
    if (heli->PPhysicsShell())
        heli->PPhysicsShell()->SetTransform(heli->XFORM(), mh_unspecified);

    // Combat: run the heli's real weapons at the host's target for the visuals;
    // like an NPC mirror's, they deal no damage. UpdateWeapons also turns the
    // barrel toward the target.
    if (heli->state() != CHelicopter::eDead)
    {
        if (has_enemy) { heli->m_enemy.type = eEnemyPoint; heli->m_enemy.destEnemyPos = enemy_pos; }
        else           { heli->m_enemy.type = eEnemyNone; }
        heli->UpdateWeapons();
    }

    // Damage smoke/flame: host streams m_flame_started (health < flame_start_health);
    // the mirror has no brain to trigger it, so start it here once.
    if (flaming && !heli->m_flame_started)
        heli->StartFlame();

    if (heli->m_engineSound._feedback())
        heli->m_engineSound.set_position(heli->XFORM().c);
    if (heli->m_brokenSound._feedback())
        heli->m_brokenSound.set_position(heli->XFORM().c);
    heli->UpdateHeliParticles();
    if (IKinematics* kinematics = smart_cast<IKinematics*>(heli->Visual()))
        kinematics->CalculateBones();
}

// Network

void xrr_heli_host_tick(XrrHost& host, u32 dt_ms)
{
    if (!host.net.has_active_peers()) return;

    s_host_level->emit_accum += dt_ms;
    if (s_host_level->emit_accum < EMIT_PERIOD_MS) return;
    s_host_level->emit_accum -= EMIT_PERIOD_MS;

    if (!g_pGameLevel || s_level->helis.empty()) return;

    XrrWriter writer;
    writer.w_u32(Device.dwTimeGlobal);
    u16 count = 0;
    const size_t count_off = writer.buf.size();
    writer.w_u16(0);  // placeholder

    for (u16 id : s_level->helis)
    {
        CObject* obj = Level().Objects.net_Find(id);
        CHelicopter* heli = smart_cast<CHelicopter*>(obj);
        if (!heli) continue;

        const Fmatrix& xf = heli->XFORM();
        Fquaternion quat;
        quat.set(xf);
        const bool dead      = (heli->state() == CHelicopter::eDead);
        const bool has_enemy = !dead && heli->isOnAttack();
        const bool flaming   = heli->m_flame_started;
        const u8   flags      = (dead ? 0x1u : 0u) | (has_enemy ? 0x2u : 0u) | (flaming ? 0x4u : 0u);

        writer.w_u16(id);
        writer.w_vec3(xf.c);
        writer.w_quat(quat);
        writer.w_u8(flags);
        if (has_enemy)
            writer.w_vec3(heli->GetEnemyPos());
        ++count;
    }

    if (count == 0) return;
    memcpy(writer.buf.data() + count_off, &count, 2);
    host.net.send_rpc_all_unreliable(XrrMsgType::HELI_STATE, writer.buf);
}

void xrr_handle_heli_state(XrrReader& rd)
{
    const u32 host_ms = rd.r_u32();
    const u16 count   = rd.r_u16();
    if (!rd.good()) return;
    PeerHeliLevelState& level = *s_peer_level;
    if (level.have_state_ms && xrr_ms_diff(host_ms, level.last_state_ms) <= 0) return;
    level.last_state_ms = host_ms;
    level.have_state_ms = true;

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

        HeliSnap& snap = level.snaps[id];
        snap.prev_ms   = snap.curr_ms;
        snap.prev_pos  = snap.curr_pos;
        snap.prev_quat = snap.curr_quat;
        snap.curr_ms   = now;
        snap.curr_pos  = pos;
        snap.curr_quat = quat;
        snap.curr_has_enemy = has_enemy;
        snap.curr_enemy_pos = epos;
        snap.curr_flaming   = flaming;
        if (!snap.has_prev && snap.prev_ms != 0)
            snap.has_prev = true;

        // A state, not an edge: a joiner learns of a dead hull from the stream alone.
        // A pending EXPLODE outranks it.
        if (dead && !snap.curr_dead)
            level.pending.emplace(id, HELI_EVT_DEATH);
        snap.curr_dead = dead;
    }
}

void xrr_handle_heli_lifecycle(XrrReader& rd)
{
    const u16 id  = rd.r_u16();
    const u8  evt = rd.r_u8();
    if (!rd.good() || evt != HELI_EVT_EXPLODE) return;
    s_peer_level->pending[id] = evt;
}

void xrr_handle_peer_heli_hit(XrrUp& up)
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
    s_peer_level->snaps.erase(id);
    s_peer_level->pending.erase(id);
}

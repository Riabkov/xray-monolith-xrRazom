#include "stdafx.h"
#include "pch_script.h"
#include "xrr_physics_sync.h"
#include "xrr_mirror_map.h"
#include "xrr_telekinesis_sync.h"
#include "xrr_vehicle_sync.h"
#include "../core/xrr_perf_stats.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_net_rpc.h"
#include "../net/xrr_dispatch_ctx.h"
#include "../net/xrr_host_clock.h"
#include "../core/xrr_engine_bridge.h"
#include "Level.h"
#include "../../xrEngine/xr_object_list.h"
#include "PhysicsShellHolder.h"
#include "Entity.h"
#include "GameObject.h"
#include "Actor.h"
#include "actor_defs.h"
#include "inventory_item.h"
#include "Artefact.h"
#include "ExplosiveItem.h"
#include "Missile.h"
#include "PhysicObject.h"
#include "../../xrServerEntities/PHSynchronize.h"
#include "../../xrphysics/PhysicsShell.h"
#include "../../xrphysics/IPhysicsShellHolder.h"
#include "../../xrphysics/PHCharacter.h"
#include "../../xrphysics/PhysicsCommon.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "xrServer_Objects_ALife.h"
#include "ai_space.h"

// Wire format

static constexpr u8  FLAG_ENABLED     = 0x01;
static constexpr u8  FLAG_HAS_LINVEL  = 0x02;
static constexpr u8  FLAG_HAS_ANGVEL  = 0x04;
static constexpr u8  FLAG_SETTLED     = 0x08;  // a keep-alive: never a send-interval sample

static constexpr float VEL_Q16_MIN    = -32.f;
static constexpr float VEL_Q16_MAX    =  32.f;
static constexpr float AVEL_Q16_MIN   = -32.f;
static constexpr float AVEL_Q16_MAX   =  32.f;

// Thresholds

static constexpr u32   HOUSEKEEP_PERIOD_MS  = 100;   // 10 Hz settle/change detection
static constexpr u32   SCAN_PERIOD_MS       = 1000;  // 1 Hz proximity scan
static constexpr float POS_DELTA_SQ         = 0.03f * 0.03f;  // 3 cm
static constexpr float QUAT_DOT_THRESHOLD   = 0.9998f;        // ~2 degrees
static constexpr float DISPLACED_SQ         = 0.10f * 0.10f;  // 10 cm from spawn
static constexpr float SETTLED_DISPLACED_SQ = 0.30f * 0.30f;  // 30 cm from settled pos to re-track
static constexpr float SCAN_RANGE           = 50.f;
static constexpr float CULL_RANGE_SQ        = 100.f * 100.f;
static constexpr u32   GRACE_MS             = 3000;
static constexpr float LINVEL_ZERO_SQ       = 0.001f;
static constexpr float ANGVEL_ZERO_SQ       = 0.001f;

// Peer props move only by these broadcasts, so near ones need a higher rate.
static constexpr float PHYS_BAND_NEAR_SQ    = 10.f * 10.f;
static constexpr float PHYS_BAND_MID_SQ     = 25.f * 25.f;
static constexpr float PHYS_BAND_FAR_SQ     = 50.f * 50.f;

// Keeps PHYS_SKIP_* counts in 60 Hz ticks regardless of host FPS.
static constexpr u32   EMIT_PERIOD_MS       = 16;   // ~60 Hz

static constexpr u32   PHYS_SKIP_NEAR       = 1;    // every tick  (~60 Hz)
static constexpr u32   PHYS_SKIP_MID        = 3;    // ~20 Hz
static constexpr u32   PHYS_SKIP_FAR        = 8;    // ~7.5 Hz
static constexpr u32   PHYS_SKIP_VERY_FAR   = 20;   // ~3 Hz

static constexpr u32   PHYS_AMORT_CAP       = 16;   // max entries written per host frame

static constexpr u8    SETTLED_ITEM_FINAL_EMITS    = 3;
static constexpr u32   SETTLED_ITEM_REEMIT_MS      = 500;
static constexpr u32   SETTLED_REBROADCAST_NEAR_MS = 500;
static constexpr u32   SETTLED_REBROADCAST_FAR_MS  = 3000;

static u32 phys_skip_for_dist_sq(float dist_sq)
{
    if (dist_sq <= PHYS_BAND_NEAR_SQ) return PHYS_SKIP_NEAR;
    if (dist_sq <= PHYS_BAND_MID_SQ)  return PHYS_SKIP_MID;
    if (dist_sq <= PHYS_BAND_FAR_SQ)  return PHYS_SKIP_FAR;
    return PHYS_SKIP_VERY_FAR;
}

static bool is_physics_prop(CObject* obj, bool on_host)
{
    CGameObject* go = smart_cast<CGameObject*>(obj);
    if (!go) return false;
    if (smart_cast<CEntity*>(obj)) return false;
    // A path artefact keeps ARTIFACT_POS. The host alone decides: a peer may not have
    // the path yet, so it takes any host entry for a parentless artefact.
    if (CArtefact* af = smart_cast<CArtefact*>(obj))
    {
        if (af->H_Parent()) return false;
        if (on_host && af->GetPatrolVertexId() != u16(-1)) return false;
    }
    CPhysicsShellHolder* psh = go->cast_physics_shell_holder();
    if (!psh || !psh->PPhysicsShell()) return false;
    // A held grenade's shell activates only on the thrown m_fake_missile.
    if (!psh->PPhysicsShell()->isActive()) return false;
    if (psh->PHGetSyncItemsNumber() == 0) return false;
    // Doors run their own script state machine on both sides; driving their
    // transform would fight the door's joint forces.
    if (CPhysicObject* po = smart_cast<CPhysicObject*>(obj))
    {
        Fvector door_closed, door_open;
        if (po->Visual() && po->get_door_vectors(door_closed, door_open))
            return false;
    }
    return true;
}

// Nobody stands on loose loot, so once settled it retires from tracking
// instead of keeping the props' keep-alive.
static bool is_generic_world_item(CObject* obj)
{
    return smart_cast<CInventoryItem*>(obj)
        && !smart_cast<CExplosiveItem*>(obj)
        && !smart_cast<CMissile*>(obj);
}

static float dist_sq_to_nearest_player(const Fvector& pos,
                                        const xr_vector<Fvector>& players)
{
    float best = FLT_MAX;
    for (const Fvector& player_pos : players)
    {
        const float dist = player_pos.distance_to_sqr(pos);
        if (dist < best) best = dist;
    }
    return best;
}

static bool get_player_positions(XrrHost& host, xr_vector<Fvector>& out)
{
    CObject* actor = Level().CurrentEntity();
    if (!actor) return false;
    out.clear();
    out.push_back(actor->Position());

    for (u32 hid : host.net.dummies().ids())
    {
        if (CObject* dummy = Level().Objects.net_Find(static_cast<u16>(hid)))
            out.push_back(dummy->Position());
    }
    return true;
}

static CObject* resolve_object(u16 id) { return xrr_net_find(id); }

// Per-tick scratch at file scope so capacity survives across ticks.
namespace
{
    struct Eligible { u16 id; PhysSyncEntry* entry; SPHNetState st; bool settled; };
}
static xr_vector<Eligible> s_tick_eligible;
static xr_vector<u16>      s_tick_to_erase;
static xr_vector<Fvector>  s_tick_players;
static XrrWriter           s_tick_writer;

static bool is_character_near(CObject* prop, float range,
                              const xr_vector<Fvector>& players)
{
    if (!prop) return false;
    const Fvector& prop_pos = prop->Position();
    const float range_sq = range * range;
    for (const Fvector& player_pos : players)
        if (prop_pos.distance_to_sqr(player_pos) < range_sq)
            return true;
    return false;
}

static void write_phys_entry(XrrWriter& writer, u16 object_id, const SPHNetState& st,
                              bool is_settled)
{
    u8 flags = 0;
    if (st.enabled)                                         flags |= FLAG_ENABLED;
    bool has_lv = st.linear_vel.square_magnitude()  > LINVEL_ZERO_SQ;
    bool has_av = st.angular_vel.square_magnitude() > ANGVEL_ZERO_SQ;
    if (has_lv)                                             flags |= FLAG_HAS_LINVEL;
    if (has_av)                                             flags |= FLAG_HAS_ANGVEL;
    if (is_settled)                                         flags |= FLAG_SETTLED;

    writer.w_u16(object_id);
    writer.w_u8(flags);
    writer.w_vec3(st.position);
    writer.w_quat_q8(st.quaternion);

    if (has_lv)
    {
        writer.w_float_q16(st.linear_vel.x, VEL_Q16_MIN, VEL_Q16_MAX);
        writer.w_float_q16(st.linear_vel.y, VEL_Q16_MIN, VEL_Q16_MAX);
        writer.w_float_q16(st.linear_vel.z, VEL_Q16_MIN, VEL_Q16_MAX);
    }
    if (has_av)
    {
        writer.w_float_q16(st.angular_vel.x, AVEL_Q16_MIN, AVEL_Q16_MAX);
        writer.w_float_q16(st.angular_vel.y, AVEL_Q16_MIN, AVEL_Q16_MAX);
        writer.w_float_q16(st.angular_vel.z, AVEL_Q16_MIN, AVEL_Q16_MAX);
    }
}

static bool read_phys_entry(XrrReader& rd, u16& out_id, SPHNetState& st,
                            bool* out_settled = nullptr)
{
    out_id = rd.r_u16();
    u8 flags = rd.r_u8();
    if (out_settled) *out_settled = (flags & FLAG_SETTLED) != 0;
    st.position   = rd.r_vec3();
    st.quaternion = rd.r_quat_q8();
    st.previous_position = st.position;
    st.previous_quaternion = st.quaternion;
    st.enabled = !!(flags & FLAG_ENABLED);

    if (flags & FLAG_HAS_LINVEL)
    {
        st.linear_vel.x = rd.r_float_q16(VEL_Q16_MIN, VEL_Q16_MAX);
        st.linear_vel.y = rd.r_float_q16(VEL_Q16_MIN, VEL_Q16_MAX);
        st.linear_vel.z = rd.r_float_q16(VEL_Q16_MIN, VEL_Q16_MAX);
    }
    else
        st.linear_vel.set(0.f, 0.f, 0.f);

    if (flags & FLAG_HAS_ANGVEL)
    {
        st.angular_vel.x = rd.r_float_q16(AVEL_Q16_MIN, AVEL_Q16_MAX);
        st.angular_vel.y = rd.r_float_q16(AVEL_Q16_MIN, AVEL_Q16_MAX);
        st.angular_vel.z = rd.r_float_q16(AVEL_Q16_MIN, AVEL_Q16_MAX);
    }
    else
        st.angular_vel.set(0.f, 0.f, 0.f);

    st.force.set(0.f, 0.f, 0.f);
    st.torque.set(0.f, 0.f, 0.f);

    return rd.good();
}

void XrrPhysBroadcast::mark_interesting(u16 object_id)
{
    m_settled.erase(object_id);

    if (m_tracked.count(object_id)) return;

    PhysSyncEntry entry{};
    entry.last_sent_frame  = 0;
    entry.last_sent_ms     = 0;
    entry.motion.last_moved_ms = Device.dwTimeGlobal;
    entry.last_sent_pos.set(0.f, 0.f, 0.f);
    entry.last_sent_qx = entry.last_sent_qy = entry.last_sent_qz = 0.f;
    entry.last_sent_qw = 1.f;
    entry.grace_expire  = 0;
    m_tracked[object_id] = entry;
}

// Peer-side snapshot interpolation

// Playback delay = the prop's own send interval + this margin for transit jitter
// and host-frame quantization, so a near prop at 60 Hz plays ~37 ms behind.
static constexpr float DELAY_MARGIN_MS = 20.f;
static constexpr float DELAY_MIN_MS    = 30.f;
static constexpr float DELAY_MAX_MS    = 250.f;
// Delay change per ms elapsed: a band change re-times playback at <=10% speed skew.
static constexpr float DELAY_SLEW      = 0.1f;
// A longer gap is a body resting under the dead band, not its send cadence. The
// senders' side of this: while XrrMotionGate::active, consecutive unsettled samples
// are at most this far apart (bar the very-far prop band, played as level of detail).
static constexpr u32   INTERVAL_SAMPLE_MAX_MS = 150;
static_assert(XrrMotionGate::SLOW_PERIOD_MS < INTERVAL_SAMPLE_MAX_MS, "slow cadence must stay learnable");

void XrrMotionGate::housekeep(u32 now, const Fvector& pos, const Fquaternion& quat)
{
    if (has_hk)
    {
        float dot = hk_q.x * quat.x + hk_q.y * quat.y + hk_q.z * quat.z + hk_q.w * quat.w;
        if (dot < 0.f) dot = -dot;
        if (hk_pos.distance_to_sqr(pos) > KIN_NOOP_POS_EPS_SQ || dot < KIN_NOOP_QUAT_DOT)
            last_moved_ms = now;
    }
    hk_pos = pos;
    hk_q   = quat;
    has_hk = true;
}

void xrr_kin_push(KinObjectState& state, u32 stamp, bool settled,
                  const Fvector& pos, const Fquaternion& quat)
{
    if (state.count > 0)
    {
        const KinSnap& newest = state.snaps[state.count - 1];
        const s32 gap = xrr_ms_diff(stamp, newest.host_ms);
        if (gap <= 0) return;   // duplicate or reordered

        if (!settled && !newest.settled && static_cast<u32>(gap) <= INTERVAL_SAMPLE_MAX_MS)
        {
            // Rises fast so a stretched cadence stops causing holds at once; falls slowly.
            const float sample_ms = float(gap);
            if (state.interval_ms == 0.f)    state.interval_ms = sample_ms;
            else if (sample_ms > state.interval_ms)  state.interval_ms += (sample_ms - state.interval_ms) * 0.5f;
            else                         state.interval_ms += (sample_ms - state.interval_ms) * 0.1f;
        }
    }

    if (state.count == KinObjectState::RING)
        std::rotate(state.snaps, state.snaps + 1, state.snaps + KinObjectState::RING);
    else
        ++state.count;

    KinSnap& snap = state.snaps[state.count - 1];
    snap.host_ms = stamp;
    snap.pos     = pos;
    snap.quat    = quat;
    snap.settled = settled;
}

bool xrr_kin_sample(KinObjectState& state, u32 clock_now, u32 dt_ms,
                    Fvector& pos, Fquaternion& quat, Fvector& lin_vel)
{
    if (state.interval_ms > 0.f)
    {
        const float target = std::clamp(state.interval_ms + DELAY_MARGIN_MS, DELAY_MIN_MS, DELAY_MAX_MS);
        if (state.delay_ms == 0.f)
            state.delay_ms = target;
        else
        {
            const float step = float(dt_ms) * DELAY_SLEW;
            state.delay_ms += std::clamp(target - state.delay_ms, -step, step);
        }
    }
    const float delay = state.delay_ms > 0.f ? state.delay_ms : DELAY_MIN_MS;
    const u32 render_ms = clock_now - static_cast<u32>(delay);

    const XrrBracket br = xrr_bracket_playback(render_ms, state.count,
        [&state](u8 index) { return state.snaps[index].host_ms; });
    const KinSnap& from = state.snaps[br.from];
    const KinSnap& to = state.snaps[br.to];

    pos.lerp(from.pos, to.pos, br.fraction);
    quat.slerp(from.quat, to.quat, br.fraction);

    lin_vel.set(0.f, 0.f, 0.f);
    const u8 seg_end = br.hold() ? br.from : br.to;
    if (seg_end > 0)
    {
        const KinSnap& s0 = state.snaps[seg_end - 1];
        const KinSnap& s1 = state.snaps[seg_end];
        lin_vel.sub(s1.pos, s0.pos);
        lin_vel.div(float(xrr_ms_diff(s1.host_ms, s0.host_ms)) / 1000.f);
    }
    return br.hold();
}

KinObjectState& XrrPhysBroadcast::seed_kinematic(u16 id, CPhysicsShell* shell)
{
    KinObjectState& state = m_kin_snapshots[id];

    // Never override the body's mass or gravity: an artificial mass collapses the
    // contact-clamped velocity and the host body ramps into fracture damage.
    if (shell && m_body_disabled.insert(id).second)
    {
        shell->Disable();  // no-op in this engine's ODE, kept to signal intent
    }
    return state;
}

void XrrPhysBroadcast::push_kinematic_snapshot(u16 id, u32 host_ms, bool settled,
                                                const Fvector& pos, const Fquaternion& quat,
                                                CPhysicsShell* shell)
{
    xrr_kin_push(seed_kinematic(id, shell), host_ms, settled, pos, quat);
}

void XrrPhysBroadcast::apply_kinematic_interp(u32 dt_ms)
{
    if (!g_pGameLevel) return;
    const bool clock_valid = xrr_host_clock().valid();
    const u32  host_now    = xrr_host_clock().host_now(Device.dwTimeGlobal);

    for (auto it = m_kin_snapshots.begin(); it != m_kin_snapshots.end(); )
    {
        const u16 id = it->first;
        KinObjectState& kin_state = it->second;

        // Failing now means picked up or despawned without the destroy hook; a
        // stale entry would flag the id's next object as peer-kinematic.
        CObject* obj = Level().Objects.net_Find(id);
        if (!obj || !is_physics_prop(obj, false))
        {
            m_body_disabled.erase(id);
            it = m_kin_snapshots.erase(it);
            continue;
        }
        ++it;

        if (kin_state.count == 0 || !clock_valid) continue;

        Fvector pos, lin_vel;
        Fquaternion quat;
        xrr_kin_sample(kin_state, host_now, dt_ms, pos, quat, lin_vel);

        // Before the shell resolution below, so a settled prop costs only this compare.
        float dpos_sq = 0.f;
        float qdot    = 1.f;
        if (kin_state.has_applied)
        {
            dpos_sq = kin_state.applied_pos.distance_to_sqr(pos);
            qdot = kin_state.applied_quat.x * quat.x + kin_state.applied_quat.y * quat.y
                 + kin_state.applied_quat.z * quat.z + kin_state.applied_quat.w * quat.w;
            if (qdot < 0.f) qdot = -qdot;
        }
        const bool within_eps =
            kin_state.has_applied && dpos_sq < KIN_NOOP_POS_EPS_SQ && qdot > KIN_NOOP_QUAT_DOT;

        if (within_eps)
            continue;

        CGameObject* go = smart_cast<CGameObject*>(obj);
        if (!go) continue;
        CPhysicsShellHolder* psh = go->cast_physics_shell_holder();
        if (!psh) continue;
        CPhysicsShell* shell = psh->PPhysicsShell();
        if (!shell || !shell->isActive()) continue;

        CPHSynchronize* sync = psh->PHGetSyncItem(0);
        if (!sync) continue;

        // Never zero lin_vel: the actor's contact constraint must see the prop's real
        // rate, or the host body ramps into fracture damage.
        SPHNetState state;
        state.position           = pos;
        state.previous_position  = pos;
        state.quaternion         = quat;
        state.previous_quaternion= quat;
        state.linear_vel         = lin_vel;
        state.angular_vel.set(0, 0, 0);
        state.force      .set(0, 0, 0);
        state.torque     .set(0, 0, 0);
        state.enabled            = false;  // keep disabled — no-op after first
        // set_State, not SetGlTransformDynamic: the host sends COM-space position,
        // which SetGlTransformDynamic would offset by m_mass_center.
        sync->set_State(state);

        // Update may not fire this frame for a disabled body; XFORM is bone-space.
        Fmatrix bone_xform;
        shell->InterpolateGlobalTransform(&bone_xform);
        psh->XFORM().set(bone_xform);

        kin_state.applied_pos  = pos;
        kin_state.applied_quat = quat;
        kin_state.has_applied  = true;
    }
}

// Queued: a grenade volley calls this N times a frame, and the drain walks once.
void XrrPhysBroadcast::mark_explosion_area(const Fvector& center, float radius)
{
    if (!g_pGameLevel) return;
    m_pending_explosions.push_back({ center, radius * radius });
}

void XrrPhysBroadcast::drain_pending_explosions()
{
    if (m_pending_explosions.empty()) return;
    if (!g_pGameLevel) { m_pending_explosions.clear(); return; }

    CObjectList& list = Level().Objects;
    const u32 count = list.o_count();

    for (u32 i = 0; i < count; ++i)
    {
        CObject* obj = list.o_get_by_iterator(i);
        if (!obj) continue;

        for (const PendingExplosion& pe : m_pending_explosions)
        {
            if (pe.center.distance_to_sqr(obj->Position()) > pe.radius_sq) continue;

            if (is_physics_prop(obj, true))
                mark_interesting(obj->ID());
            break;
        }
    }

    m_pending_explosions.clear();
}

void XrrPhysBroadcast::on_object_destroyed(u16 id)
{
    m_tracked.erase(id);
    m_settled.erase(id);
    // Ids recycle: a stale kinematic entry would misflag the id's next object.
    m_kin_snapshots.erase(id);
    m_body_disabled.erase(id);
}

void XrrPhysBroadcast::reset()
{
    m_tracked.clear();
    m_settled.clear();
    m_kin_snapshots.clear();
    m_body_disabled.clear();
    m_pending_explosions.clear();
    xrr_host_clock().reset();
    s_tick_eligible.clear();
    s_tick_to_erase.clear();
    s_tick_players.clear();
    s_tick_writer.buf.clear();
    m_tick = 0;
    m_emit_accum = 0;
    m_housekeep_accum = 0;
    m_scan_accum = 0;
    m_cursor = 0;
}

bool xrr_is_peer_kinematic_prop(u16 id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr) return false;
    return mgr->phys_broadcast().is_body_disabled(id) || xrr_vehicle_is_kinematic(id);
}

void XrrPhysBroadcast::on_host_tick(XrrHost& host, u32 dt_ms)
{
    if (!g_pGameLevel) return;

    m_emit_accum += dt_ms;
    if (m_emit_accum < EMIT_PERIOD_MS) return;
    m_emit_accum -= EMIT_PERIOD_MS;

    ++m_tick;

    // Before the eligible-list build, so props marked this tick ship this tick.
    drain_pending_explosions();

    xr_vector<Fvector>& players = s_tick_players;   // cleared by get_player_positions
    if (!get_player_positions(host, players))
        return;

    const u32 now = Device.dwTimeGlobal;

    m_housekeep_accum += dt_ms;
    const bool do_housekeep = m_housekeep_accum >= HOUSEKEEP_PERIOD_MS;
    if (do_housekeep) m_housekeep_accum -= HOUSEKEEP_PERIOD_MS;

    // Discovery: a chunk of Level().Objects per tick, cheapest tests first. A miss
    // from list churn mid-pass is caught next pass.
    {
        CObjectList& list = Level().Objects;
        const u32 object_count = list.o_count();
        if (object_count > 0)
        {
            const float scan_sq = SCAN_RANGE * SCAN_RANGE;
            const CALifeSimulator* alife = ai().get_alife();

            u32 chunk = object_count / 48 + 1;          // full pass in <48 ticks (~0.8 s)
            if (chunk < 64) chunk = 64;      // small levels: just finish fast
            if (chunk > object_count)  chunk = object_count;
            xrr_stats().phys_scan_visited += chunk;

            for (u32 step = 0; step < chunk; ++step)
            {
                if (m_scan_cursor >= object_count) m_scan_cursor = 0;
                CObject* obj = list.o_get_by_iterator(m_scan_cursor++);
                if (!obj) continue;
                const u16 id = static_cast<u16>(obj->ID());
                if (m_tracked.count(id)) continue;
                if (dist_sq_to_nearest_player(obj->Position(), players) > scan_sq) continue;

                auto sit = m_settled.find(id);
                if (sit != m_settled.end())
                {
                    if (obj->Position().distance_to_sqr(sit->second) < SETTLED_DISPLACED_SQ)
                        continue;
                }
                else if (alife)
                {
                    CSE_Abstract* se = alife->objects().object(id, true);
                    if (se && obj->Position().distance_to_sqr(se->o_Position) < DISPLACED_SQ)
                        continue;
                }

                if (!is_physics_prop(obj, true)) continue;   // expensive check goes last

                mark_interesting(id);
                ++xrr_stats().phys_scan_added;
            }
        }
    }

    // 1 Hz: telekinesis-grabbed props stay eagerly tracked on their own cadence.
    m_scan_accum += dt_ms;
    if (m_scan_accum >= SCAN_PERIOD_MS)
    {
        m_scan_accum -= SCAN_PERIOD_MS;
        xrr_tele_mark_grabbed_interesting(&host.net);
    }

    xr_vector<Eligible>& eligible = s_tick_eligible;
    eligible.clear();
    eligible.reserve(m_tracked.size());

    xr_vector<u16>& to_erase = s_tick_to_erase;
    to_erase.clear();

    for (auto& kv : m_tracked)
    {
        const u16 id = kv.first;
        PhysSyncEntry& entry = kv.second;

        CObject* obj = Level().Objects.net_Find(id);
        if (!obj) { to_erase.push_back(id); continue; }

        if (obj != entry.obj)
        {
            if (!is_physics_prop(obj, true)) { to_erase.push_back(id); continue; }
            entry.obj = obj;
            entry.psh = smart_cast<CGameObject*>(obj)->cast_physics_shell_holder();
            entry.generic = is_generic_world_item(obj);
        }
        CPhysicsShellHolder* psh = entry.psh;
        CPhysicsShell* shell_chk = psh ? psh->PPhysicsShell() : nullptr;
        if (!shell_chk || !shell_chk->isActive()) { to_erase.push_back(id); continue; }
        CPHSynchronize* sync = psh->PHGetSyncItem(0);
        if (!sync) { to_erase.push_back(id); continue; }

        const bool tele_grabbed = xrr_tele_is_grabbed(id);

        // A sleeping shell can't move: skip until the keep-alive is due. Side effect:
        // cull/grace on a far dormant prop can lag up to ~2x GRACE_MS.
        if (!tele_grabbed && !do_housekeep && !shell_chk->isEnabled()
            && entry.last_settled_emit_ms != 0)
        {
            const u32 bound = entry.generic
                ? SETTLED_ITEM_REEMIT_MS
                : (is_character_near(obj, 3.f, players)
                    ? SETTLED_REBROADCAST_NEAR_MS : SETTLED_REBROADCAST_FAR_MS);
            if (now - entry.last_settled_emit_ms < bound)
                continue;
        }

        SPHNetState st;
        sync->get_State(st);

        // Distance cull (uses synced position, not XFORM, to match write path)
        float d_sq = dist_sq_to_nearest_player(st.position, players);
        if (!tele_grabbed && d_sq > CULL_RANGE_SQ)
        {
            if (entry.grace_expire == 0)
                entry.grace_expire = now + GRACE_MS;
            else if (now >= entry.grace_expire)
            {
                to_erase.push_back(id);
                continue;
            }
        }
        else
        {
            entry.grace_expire = 0;
        }

        if (do_housekeep)
        {
            entry.motion.housekeep(now, st.position, st.quaternion);
            if (!tele_grabbed && !entry.motion.active(now))
                m_settled[id] = obj->Position();  // record but keep in m_tracked for keep-alive
        }

        // Settled props stay tracked: the peer's copy may still be displaced and
        // needs a keep-alive to converge against.
        const bool is_settled = !tele_grabbed && !entry.motion.active(now);

        const u32 skip = phys_skip_for_dist_sq(d_sq);
        if (skip > 1 && entry.last_sent_frame != 0
            && m_tick - entry.last_sent_frame < skip)
            continue;

        if (is_settled)
        {
            if (entry.generic)
            {
                // Final pose a few times (unreliable stream), then retire; the
                // scan re-adds it if displaced again.
                if (entry.settled_emit_count >= SETTLED_ITEM_FINAL_EMITS)
                {
                    to_erase.push_back(id);
                    continue;
                }
                if (entry.last_settled_emit_ms != 0
                    && now - entry.last_settled_emit_ms < SETTLED_ITEM_REEMIT_MS)
                    continue;
                entry.last_settled_emit_ms = now;
            }
            else
            {
                // Tighter near a character, where an imminent push wants it aligned.
                const u32 interval = is_character_near(obj, 3.f, players)
                    ? SETTLED_REBROADCAST_NEAR_MS
                    : SETTLED_REBROADCAST_FAR_MS;
                if (entry.last_settled_emit_ms != 0
                    && now - entry.last_settled_emit_ms < interval)
                    continue;
                entry.last_settled_emit_ms = now;
            }
        }
        else
        {
            float pos_d_sq = entry.last_sent_pos.distance_to_sqr(st.position);
            float qdot = entry.last_sent_qx * st.quaternion.x
                       + entry.last_sent_qy * st.quaternion.y
                       + entry.last_sent_qz * st.quaternion.z
                       + entry.last_sent_qw * st.quaternion.w;
            if (qdot < 0.f) qdot = -qdot;

            if (pos_d_sq < POS_DELTA_SQ && qdot > QUAT_DOT_THRESHOLD
                && !entry.motion.slow_due(now, now - entry.last_sent_ms))
                continue;

            // Moving again: the next settle restarts the keep-alive / retire cycle.
            entry.last_settled_emit_ms = 0;
            entry.settled_emit_count   = 0;
        }

        eligible.push_back({ id, &entry, st, is_settled });
    }

    for (u16 id : to_erase)
        m_tracked.erase(id);

    if (eligible.empty())
    {
        xrr_tele_host_tick(&host.net);
        return;
    }

    // Capped per frame so an explosion's swarm can't stall the host; the
    // round-robin cursor gives skipped entries priority next frame.
    const u32 total = static_cast<u32>(eligible.size());
    if (m_cursor >= total) m_cursor = 0;

    XrrWriter& writer = s_tick_writer;
    writer.buf.clear();
    writer.w_u32(now);
    size_t count_offset = writer.buf.size();
    writer.w_u16(0);
    u16 count = 0;
    u32 emitted = 0;

    for (u32 idx = 0; idx < total && emitted < PHYS_AMORT_CAP; ++idx)
    {
        const u32 wrapped = (m_cursor + idx) % total;
        Eligible& candidate = eligible[wrapped];

        if (writer.buf.size() > XRR_BULK_CHUNK_BYTES - 40)
        {
            memcpy(writer.buf.data() + count_offset, &count, 2);
            host.net.send_rpc_all_unreliable(XrrMsgType::PHYS_STATE_BULK, writer.buf);

            writer.buf.clear();
            writer.w_u32(now);
            count = 0;
            count_offset = writer.buf.size();
            writer.w_u16(0);
        }

        write_phys_entry(writer, candidate.id, candidate.st, candidate.settled);
        ++count;
        ++emitted;

        // Counted here, not in the filter: item retirement needs
        // SETTLED_ITEM_FINAL_EMITS writes the amort cap actually let through.
        if (candidate.settled && candidate.entry->settled_emit_count < 255)
            ++candidate.entry->settled_emit_count;

        candidate.entry->last_sent_frame = m_tick;
        candidate.entry->last_sent_ms    = now;
        candidate.entry->last_sent_pos   = candidate.st.position;
        candidate.entry->last_sent_qx    = candidate.st.quaternion.x;
        candidate.entry->last_sent_qy    = candidate.st.quaternion.y;
        candidate.entry->last_sent_qz    = candidate.st.quaternion.z;
        candidate.entry->last_sent_qw    = candidate.st.quaternion.w;
    }

    m_cursor = (m_cursor + emitted) % total;

    if (count > 0)
    {
        memcpy(writer.buf.data() + count_offset, &count, 2);
        host.net.send_rpc_all_unreliable(XrrMsgType::PHYS_STATE_BULK, writer.buf);
    }

    xrr_tele_host_tick(&host.net);
}

void XrrPhysBroadcast::on_peer_tick(u32 dt_ms)
{
    apply_kinematic_interp(dt_ms);
}

void xrr_handle_phys_state_bulk(XrrDown& down)
{
    if (!g_pGameLevel) return;

    XrrReader& rd = down.rd;
    const u32 server_ms = rd.r_u32();
    const u16 count = rd.r_u16();
    if (!rd.good()) return;
    xrr_host_clock().observe(server_ms);

    for (u16 i = 0; i < count; ++i)
    {
        u16 object_id;
        SPHNetState host_st;
        bool settled = false;
        if (!read_phys_entry(rd, object_id, host_st, &settled)) break;

        CObject* obj = resolve_object(object_id);
        if (!obj || !is_physics_prop(obj, false)) continue;

        CPhysicsShellHolder* psh = smart_cast<CGameObject*>(obj)->cast_physics_shell_holder();
        CPhysicsShell* shell = psh->PPhysicsShell();
        if (!shell) continue;

        CPHSynchronize* sync = psh->PHGetSyncItem(0);
        if (!sync) continue;

        // Vanilla's path force would push the frozen copy.
        if (CArtefact* af = smart_cast<CArtefact*>(obj))
            if (af->GetPatrolVertexId() != u16(-1))
                af->FollowByPath("NULL", 0, Fvector().set(0.f, 0.f, 0.f));

        down.peer.net.phys_broadcast().push_kinematic_snapshot(
            object_id, server_ms, settled, host_st.position, host_st.quaternion, shell);
    }
}

// target is host-canonical by adoption, so the host relays the record unchanged.
struct XrrPhysImpulseWire
{
    u16     target { 0 };
    Fvector pos    { 0.f, 0.f, 0.f };
    Fvector dir    { 0.f, 0.f, 0.f };
    float   impulse{ 0.f };
    u16     bone   { 0 };

    void write(XrrWriter& writer) const
    {
        writer.w_u16(target);
        writer.w_vec3(pos);
        writer.w_vec3(dir);
        writer.w_f32(impulse);
        writer.w_u16(bone);
    }

    bool read(XrrReader& rd)
    {
        target  = rd.r_u16();
        pos     = rd.r_vec3();
        dir     = rd.r_vec3();
        impulse = rd.r_f32();
        bone    = rd.r_u16();
        return rd.good();
    }
};

// Null when nothing was kicked.
static CObject* apply_phys_impulse(XrrReader& rd, bool on_host, XrrPhysImpulseWire& kick)
{
    if (!g_pGameLevel) return nullptr;

    if (!kick.read(rd)) return nullptr;

    CObject* obj = resolve_object(kick.target);
    if (!obj || !is_physics_prop(obj, on_host)) return nullptr;

    CPhysicsShellHolder* psh = smart_cast<CGameObject*>(obj)->cast_physics_shell_holder();
    CPhysicsShell* shell = psh->PPhysicsShell();
    if (!shell) return nullptr;

    shell->applyHit(kick.pos, kick.dir, kick.impulse, kick.bone, ALife::eHitTypeStrike);
    return obj;
}

void xrr_handle_phys_impulse(XrrUp& up)
{
    XrrPhysImpulseWire kick;
    CObject* obj = apply_phys_impulse(up.rd, true, kick);
    if (!obj) return;

    up.host.net.phys_broadcast().mark_interesting(obj->ID());

    // Relayed so other peers see a discrete kick, not a smeared state correction.
    XrrWriter writer;
    kick.write(writer);
    up.host.net.send_rpc_all_except(up.conn, XrrMsgType::PHYS_IMPULSE, writer.buf);
}

void xrr_handle_phys_impulse(XrrDown& down)
{
    XrrPhysImpulseWire kick;
    CObject* obj = apply_phys_impulse(down.rd, false, kick);
    if (!obj) return;

    down.peer.net.phys_broadcast().mark_interesting(obj->ID());
}

static void host_on_phys_impulse(XrrHost& host, const XrrPhysImpulseWire& kick)
{
    host.net.phys_broadcast().mark_interesting(kick.target);
    XrrWriter writer;
    kick.write(writer);
    host.net.send_rpc_all(XrrMsgType::PHYS_IMPULSE, writer.buf);
}

static void peer_on_phys_impulse(XrrPeer& peer, const XrrPhysImpulseWire& kick)
{
    peer.net.phys_broadcast().mark_interesting(kick.target);
    XrrWriter writer;
    kick.write(writer);
    peer.net.send_to_host_reliable(XrrMsgType::PHYS_IMPULSE, writer.buf);
}

void xrr_on_phys_impulse(u16 target_id, const Fvector& hit_pos,
                         const Fvector& dir, float impulse, u16 bone_id)
{
    XrrHost* host = xrr_host();
    XrrPeer* peer = host ? nullptr : xrr_peer();
    if (!host && !peer) return;
    if (impulse < 0.01f) return;

    XrrPhysImpulseWire kick;
    kick.target  = target_id;
    kick.pos     = hit_pos;
    kick.dir     = dir;
    kick.impulse = impulse;
    kick.bone    = bone_id;

    if (host) host_on_phys_impulse(*host, kick);
    else      peer_on_phys_impulse(*peer, kick);
}

void xrr_mark_phys_explosion(const Fvector& center, float radius)
{
    XrrHost* host = xrr_host();
    if (!host) return;
    host->net.phys_broadcast().mark_explosion_area(center, radius);
}

void xrr_physics_end_level()
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (mgr)
        mgr->phys_broadcast().reset();
    xrr_tele_cleanup_peer_effects();
}

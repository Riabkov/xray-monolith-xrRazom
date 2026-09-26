#include "stdafx.h"
#include "pch_script.h"
#include "xrr_physics_sync.h"
#include "xrr_mirror_map.h"
#include "xrr_telekinesis_sync.h"
#include "../core/xrr_perf_stats.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_net_rpc.h"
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
#include "../../xrphysics/PHObject.h"
#include "../../xrphysics/ExtendedGeom.h"
#include "../../xrphysics/IPhysicsShellHolder.h"
#include "../../xrphysics/PHCharacter.h"
#include "../../xrphysics/PhysicsCommon.h"
#include "../../3rd party/ode/include/ode/objects.h"
#include "../../3rd party/ode/include/ode/mass.h"
#include "PHMovementControl.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "xrServer_Objects_ALife.h"
#include "ai_space.h"

// Wire format

static constexpr u8  FLAG_ENABLED     = 0x01;
static constexpr u8  FLAG_HAS_LINVEL  = 0x02;
static constexpr u8  FLAG_HAS_ANGVEL  = 0x04;
static constexpr u8  FLAG_SETTLED     = 0x08;  // written by the host, ignored by the peer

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
static constexpr u32   SETTLE_MS            = 3000;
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

static bool is_physics_prop(CObject* obj)
{
    CGameObject* go = smart_cast<CGameObject*>(obj);
    if (!go) return false;
    if (smart_cast<CEntity*>(obj)) return false;
    // Artefacts have their own sync channel.
    if (smart_cast<CArtefact*>(obj)) return false;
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
    for (const Fvector& p : players)
    {
        const float d = p.distance_to_sqr(pos);
        if (d < best) best = d;
    }
    return best;
}

static bool get_player_positions(XrrNetManager* mgr, xr_vector<Fvector>& out)
{
    CObject* actor = Level().CurrentEntity();
    if (!actor) return false;
    out.clear();
    out.push_back(actor->Position());

    for (u32 hid : mgr->dummies().host_ids())
    {
        if (CObject* dummy = Level().Objects.net_Find(static_cast<u16>(hid)))
            out.push_back(dummy->Position());
    }
    return true;
}

static CObject* resolve_object(u16 id) { return xrr_resolve_host_id(id); }

// Per-tick scratch at file scope so capacity survives across ticks.
namespace
{
    struct Eligible { u16 id; PhysSyncEntry* entry; SPHNetState st; bool settled; };
}
static xr_vector<Eligible> s_tick_eligible;
static xr_vector<u16>      s_tick_to_erase;
static xr_vector<Fvector>  s_tick_players;
static XrrWriter           s_tick_writer;

static bool character_above_bbox(CObject* prop, const Fvector& char_pos)
{
    ICollisionForm* cform = prop->CFORM();
    if (!cform) return false;
    const Fbox& bb = cform->getBBox();
    Fvector half_extent;
    bb.getradius(half_extent);
    const float xz_half  = (half_extent.x > half_extent.z) ? half_extent.x : half_extent.z;
    const float xz_thr   = xz_half * 0.7f;
    const Fvector& prop_pos = prop->Position();
    const float dx = char_pos.x - prop_pos.x;
    const float dz = char_pos.z - prop_pos.z;
    if (dx*dx + dz*dz > xz_thr * xz_thr) return false;
    return char_pos.y > prop_pos.y;
}

static bool is_character_on_top(CObject* prop, const xr_vector<Fvector>& players)
{
    if (!prop) return false;
    for (const Fvector& p : players)
        if (character_above_bbox(prop, p))
            return true;
    return false;
}

static bool is_character_near(CObject* prop, float range,
                              const xr_vector<Fvector>& players)
{
    if (!prop) return false;
    const Fvector& prop_pos = prop->Position();
    const float range_sq = range * range;
    for (const Fvector& p : players)
        if (prop_pos.distance_to_sqr(p) < range_sq)
            return true;
    return false;
}

static void write_phys_entry(XrrWriter& w, u16 object_id, const SPHNetState& st,
                              bool is_settled)
{
    u8 flags = 0;
    if (st.enabled)                                         flags |= FLAG_ENABLED;
    bool has_lv = st.linear_vel.square_magnitude()  > LINVEL_ZERO_SQ;
    bool has_av = st.angular_vel.square_magnitude() > ANGVEL_ZERO_SQ;
    if (has_lv)                                             flags |= FLAG_HAS_LINVEL;
    if (has_av)                                             flags |= FLAG_HAS_ANGVEL;
    if (is_settled)                                         flags |= FLAG_SETTLED;

    w.w_u16(object_id);
    w.w_u8(flags);
    w.w_vec3(st.position);
    w.w_quat_q8(st.quaternion);

    if (has_lv)
    {
        w.w_float_q16(st.linear_vel.x, VEL_Q16_MIN, VEL_Q16_MAX);
        w.w_float_q16(st.linear_vel.y, VEL_Q16_MIN, VEL_Q16_MAX);
        w.w_float_q16(st.linear_vel.z, VEL_Q16_MIN, VEL_Q16_MAX);
    }
    if (has_av)
    {
        w.w_float_q16(st.angular_vel.x, AVEL_Q16_MIN, AVEL_Q16_MAX);
        w.w_float_q16(st.angular_vel.y, AVEL_Q16_MIN, AVEL_Q16_MAX);
        w.w_float_q16(st.angular_vel.z, AVEL_Q16_MIN, AVEL_Q16_MAX);
    }
}

static bool read_phys_entry(XrrReader& rd, u16& out_id, SPHNetState& st)
{
    out_id = rd.r_u16();
    u8 flags = rd.r_u8();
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

    PhysSyncEntry e{};
    e.last_sent_frame  = 0;
    e.last_changed_ms  = Device.dwTimeGlobal;
    e.last_sent_pos.set(0.f, 0.f, 0.f);
    e.last_scan_pos.set(0.f, 0.f, 0.f);
    e.last_sent_qx = e.last_sent_qy = e.last_sent_qz = 0.f;
    e.last_sent_qw = 1.f;
    e.grace_expire  = 0;
    m_tracked[object_id] = e;
}

// Peer-side snapshot interpolation

// The peer renders props this far behind the host, smoothing host ODE jitter.
static constexpr u32 INTERP_DELAY_MS = 100;

// Props whose ODE auto-disable the proxy contact callback already cleared.
// Erase wherever an id's identity can change, or a reused id skips the clear.
static xr_set<u16> g_proxy_autodisable_off;

// Below this, skip the re-apply: re-teleporting a settled prop to the same pose
// every frame slides a rider standing on it.
static constexpr float KIN_NOOP_POS_EPS_SQ = 0.002f * 0.002f;  // 2 mm
static constexpr float KIN_NOOP_QUAT_DOT   = 0.99998f;         // ~0.7 deg

void XrrPhysBroadcast::push_kinematic_snapshot(u16 id, const Fvector& pos,
                                                const Fquaternion& quat,
                                                CPhysicsShell* shell)
{
    auto& s = m_kin_snapshots[id];
    s.prev_ms   = s.curr_ms;
    s.prev_pos  = s.curr_pos;
    s.prev_quat = s.curr_quat;
    s.curr_ms   = Device.dwTimeGlobal;
    s.curr_pos  = pos;
    s.curr_quat = quat;
    if (!s.has_prev && s.prev_ms != 0)
        s.has_prev = true;

    // Never override the body's mass or gravity: an artificial mass collapses the
    // contact-clamped velocity and the host body ramps into fracture damage.
    if (shell && m_body_disabled.insert(id).second)
    {
        shell->Disable();  // no-op in this engine's ODE, kept to signal intent
    }
}

void XrrPhysBroadcast::apply_kinematic_interp()
{
    if (!g_pGameLevel) return;
    const u32 now_ms = Device.dwTimeGlobal;
    if (now_ms <= INTERP_DELAY_MS) return;
    const u32 render_ms = now_ms - INTERP_DELAY_MS;

    for (auto it = m_kin_snapshots.begin(); it != m_kin_snapshots.end(); )
    {
        const u16 id = it->first;
        KinObjectState& s = it->second;

        // Failing now means picked up or despawned without the destroy hook; a
        // stale entry would flag the id's next object as peer-kinematic.
        CObject* obj = Level().Objects.net_Find(id);
        if (!obj || !is_physics_prop(obj))
        {
            m_body_disabled.erase(id);
            g_proxy_autodisable_off.erase(id);
            it = m_kin_snapshots.erase(it);
            continue;
        }
        ++it;

        if (!s.has_prev) continue;  // need 2 snapshots to interpolate

        float t;
        if (s.curr_ms <= s.prev_ms)
            t = 1.f;
        else if (render_ms <= s.prev_ms)
            t = 0.f;
        else if (render_ms >= s.curr_ms)
            t = 1.f;  // extrapolation cap — hold at latest
        else
            t = float(render_ms - s.prev_ms) / float(s.curr_ms - s.prev_ms);

        Fvector pos;
        pos.lerp(s.prev_pos, s.curr_pos, t);
        Fquaternion quat;
        quat.slerp(s.prev_quat, s.curr_quat, t);

        // Before the shell resolution below, so a settled prop costs only this compare.
        float dpos_sq = 0.f;
        float qdot    = 1.f;
        if (s.has_applied)
        {
            dpos_sq = s.applied_pos.distance_to_sqr(pos);
            qdot = s.applied_quat.x * quat.x + s.applied_quat.y * quat.y
                 + s.applied_quat.z * quat.z + s.applied_quat.w * quat.w;
            if (qdot < 0.f) qdot = -qdot;
        }
        const bool within_eps =
            s.has_applied && dpos_sq < KIN_NOOP_POS_EPS_SQ && qdot > KIN_NOOP_QUAT_DOT;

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
        Fvector lin_vel{ 0, 0, 0 };
        if (s.curr_ms > s.prev_ms)
        {
            const float dt_s = float(s.curr_ms - s.prev_ms) / 1000.f;
            lin_vel.sub(s.curr_pos, s.prev_pos);
            lin_vel.div(dt_s);
        }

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

        s.applied_pos  = pos;
        s.applied_quat = quat;
        s.has_applied  = true;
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
    const u32 n = list.o_count();

    for (u32 i = 0; i < n; ++i)
    {
        CObject* obj = list.o_get_by_iterator(i);
        if (!obj) continue;

        for (const PendingExplosion& pe : m_pending_explosions)
        {
            if (pe.center.distance_to_sqr(obj->Position()) > pe.radius_sq) continue;

            if (is_physics_prop(obj))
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
    g_proxy_autodisable_off.erase(id);
}

void XrrPhysBroadcast::reset()
{
    m_tracked.clear();
    m_settled.clear();
    m_kin_snapshots.clear();
    m_body_disabled.clear();
    m_pending_explosions.clear();
    g_proxy_autodisable_off.clear();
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

// CPHDisablingFull sleeps a low-motion body; contacts keep firing but it stops
// integrating until woken here.
static void proxy_contact_log_cb(bool& /*do_colide*/, bool bo1, dContact& c,
                                  SGameMtl*, SGameMtl*)
{
    if (!xrr_session_active()) return;
    dxGeomUserData* other_gd = bo1
        ? PHRetrieveGeomUserData(c.geom.g2)
        : PHRetrieveGeomUserData(c.geom.g1);
    if (!other_gd || !other_gd->ph_ref_object) return;
    CObject* other = Level().Objects.net_Find(other_gd->ph_ref_object->ObjectID());
    if (!other) return;

    // Corpses too: this callback replaces the engine's default auto-wake.
    const u16  oid     = static_cast<u16>(other->ID());
    const bool is_prop = is_physics_prop(other);
    bool is_corpse = false;
    if (!is_prop)
    {
        XrrNetManager* cmgr = XrrNetManager::get();
        is_corpse = cmgr && cmgr->corpse_broadcast().is_tracked(oid);
    }
    if (!is_prop && !is_corpse) return;

    dGeomID our_geom   = bo1 ? c.geom.g1 : c.geom.g2;
    dGeomID other_geom = bo1 ? c.geom.g2 : c.geom.g1;
    dBodyID our_body   = dGeomGetBody(our_geom);
    dBodyID other_body = dGeomGetBody(other_geom);
    if (!our_body || !other_body) return;

    // Wakes all three engine disable layers. Corpses keep auto-disable: they
    // must re-sleep after the push to emit a SETTLED frame.
    if (is_prop && g_proxy_autodisable_off.find(oid) == g_proxy_autodisable_off.end())
    {
        dBodySetAutoDisableFlag(other_body, 0);
        g_proxy_autodisable_off.insert(oid);
    }
    CPhysicsShell* shell = nullptr;
    if (CGameObject* go = smart_cast<CGameObject*>(other))
    {
        if (CPhysicsShellHolder* psh = go->cast_physics_shell_holder())
            shell = psh->PPhysicsShell();
    }
    if (shell)
        shell->Enable();
    if (CPHObject* obj = other_gd->ph_object)
    {
        if (!obj->is_active())
            obj->activate();
    }
    if (!dBodyIsEnabled(other_body))
        dBodyEnable(other_body);
}

void xrr_install_proxy_contact_logger(CPHMovementControl* mc)
{
    if (mc) mc->SetOjectContactCallback(&proxy_contact_log_cb);
}

bool xrr_is_peer_kinematic_prop(u16 id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr) return false;
    return mgr->phys_broadcast().is_body_disabled(id);
}

void XrrPhysBroadcast::on_host_tick(u32 dt_ms, XrrNetManager* mgr)
{
    if (!g_pGameLevel) return;

    m_emit_accum += dt_ms;
    if (m_emit_accum < EMIT_PERIOD_MS) return;
    m_emit_accum -= EMIT_PERIOD_MS;

    ++m_tick;

    // Before the eligible-list build, so props marked this tick ship this tick.
    drain_pending_explosions();

    xr_vector<Fvector>& players = s_tick_players;   // cleared by get_player_positions
    if (!get_player_positions(mgr, players))
        return;

    const u32 now = Device.dwTimeGlobal;

    m_housekeep_accum += dt_ms;
    const bool do_housekeep = m_housekeep_accum >= HOUSEKEEP_PERIOD_MS;
    if (do_housekeep) m_housekeep_accum -= HOUSEKEEP_PERIOD_MS;

    // Discovery: a chunk of Level().Objects per tick, cheapest tests first. A miss
    // from list churn mid-pass is caught next pass.
    {
        CObjectList& list = Level().Objects;
        const u32 n = list.o_count();
        if (n > 0)
        {
            const float scan_sq = SCAN_RANGE * SCAN_RANGE;
            const CALifeSimulator* alife = ai().get_alife();

            u32 chunk = n / 48 + 1;          // full pass in <48 ticks (~0.8 s)
            if (chunk < 64) chunk = 64;      // small levels: just finish fast
            if (chunk > n)  chunk = n;
            xrr_stats().phys_scan_visited += chunk;

            for (u32 c = 0; c < chunk; ++c)
            {
                if (m_scan_cursor >= n) m_scan_cursor = 0;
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

                if (!is_physics_prop(obj)) continue;   // expensive check goes last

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
        xrr_tele_mark_grabbed_interesting(mgr);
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
            if (!is_physics_prop(obj)) { to_erase.push_back(id); continue; }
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

        // At 10 Hz, not broadcast rate: slow motion sampled per frame never crosses POS_DELTA_SQ.
        if (do_housekeep)
        {
            float scan_d_sq = entry.last_scan_pos.distance_to_sqr(st.position);
            entry.last_scan_pos = st.position;
            if (scan_d_sq > POS_DELTA_SQ)
                entry.last_changed_ms = now;

            if (!tele_grabbed && now - entry.last_changed_ms > SETTLE_MS)
                m_settled[id] = obj->Position();  // record but keep in m_tracked for keep-alive
        }

        // Settled props stay tracked: the peer's copy may still be displaced and
        // needs a keep-alive to converge against.
        const bool is_settled = !tele_grabbed
            && now - entry.last_changed_ms > SETTLE_MS;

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

            if (pos_d_sq < POS_DELTA_SQ && qdot > QUAT_DOT_THRESHOLD)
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
        xrr_tele_host_tick(mgr);
        return;
    }

    // Capped per frame so an explosion's swarm can't stall the host; the
    // round-robin cursor gives skipped entries priority next frame.
    const u32 total = static_cast<u32>(eligible.size());
    if (m_cursor >= total) m_cursor = 0;

    XrrWriter& w = s_tick_writer;
    w.buf.clear();
    w.w_u32(now);
    size_t count_offset = w.buf.size();
    w.w_u16(0);
    u16 count = 0;
    u32 emitted = 0;

    for (u32 idx = 0; idx < total && emitted < PHYS_AMORT_CAP; ++idx)
    {
        const u32 wrapped = (m_cursor + idx) % total;
        Eligible& e = eligible[wrapped];

        if (w.buf.size() > XRR_BULK_CHUNK_BYTES - 40)
        {
            memcpy(w.buf.data() + count_offset, &count, 2);
            mgr->send_rpc_all_unreliable(XrrMsgType::PHYS_STATE_BULK, w.buf);

            w.buf.clear();
            w.w_u32(now);
            count = 0;
            count_offset = w.buf.size();
            w.w_u16(0);
        }

        write_phys_entry(w, e.id, e.st, e.settled);
        ++count;
        ++emitted;

        // Counted here, not in the filter: item retirement needs
        // SETTLED_ITEM_FINAL_EMITS writes the amort cap actually let through.
        if (e.settled && e.entry->settled_emit_count < 255)
            ++e.entry->settled_emit_count;

        e.entry->last_sent_frame = m_tick;
        e.entry->last_sent_pos   = e.st.position;
        e.entry->last_sent_qx    = e.st.quaternion.x;
        e.entry->last_sent_qy    = e.st.quaternion.y;
        e.entry->last_sent_qz    = e.st.quaternion.z;
        e.entry->last_sent_qw    = e.st.quaternion.w;
    }

    m_cursor = (m_cursor + emitted) % total;

    if (count > 0)
    {
        memcpy(w.buf.data() + count_offset, &count, 2);
        mgr->send_rpc_all_unreliable(XrrMsgType::PHYS_STATE_BULK, w.buf);
    }

    xrr_tele_host_tick(mgr);
}

void XrrPhysBroadcast::on_peer_tick(u32 dt_ms, XrrNetManager* mgr)
{
    apply_kinematic_interp();
}

void xrr_handle_phys_state_bulk(XrrReader& rd)
{
    if (!g_pGameLevel) return;

    const u32 server_tick = rd.r_u32();
    (void)server_tick;
    const u16 count = rd.r_u16();

    for (u16 i = 0; i < count; ++i)
    {
        u16 object_id;
        SPHNetState host_st;
        if (!read_phys_entry(rd, object_id, host_st)) break;

        CObject* obj = resolve_object(object_id);
        if (!obj || !is_physics_prop(obj)) continue;

        CPhysicsShellHolder* psh = smart_cast<CGameObject*>(obj)->cast_physics_shell_holder();
        CPhysicsShell* shell = psh->PPhysicsShell();
        if (!shell) continue;

        CPHSynchronize* sync = psh->PHGetSyncItem(0);
        if (!sync) continue;

        XrrNetManager* mgr = XrrNetManager::get();
        if (!mgr) continue;
        // Peer-local id, not the wire id: apply_kinematic_interp net_Finds this
        // key, so a host id that differs locally would freeze the prop.
        const u16 local_id = static_cast<u16>(obj->ID());
        mgr->phys_broadcast().push_kinematic_snapshot(
            local_id, host_st.position, host_st.quaternion, shell);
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

    void write(XrrWriter& w) const
    {
        w.w_u16(target);
        w.w_vec3(pos);
        w.w_vec3(dir);
        w.w_f32(impulse);
        w.w_u16(bone);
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

void xrr_handle_phys_impulse(XrrReader& rd, HSteamNetConnection sender)
{
    if (!g_pGameLevel) return;

    XrrPhysImpulseWire kick;
    if (!kick.read(rd)) return;

    CObject* obj = resolve_object(kick.target);
    if (!obj || !is_physics_prop(obj)) return;

    CPhysicsShellHolder* psh = smart_cast<CGameObject*>(obj)->cast_physics_shell_holder();
    CPhysicsShell* shell = psh->PPhysicsShell();
    if (!shell) return;

    shell->applyHit(kick.pos, kick.dir, kick.impulse, kick.bone, ALife::eHitTypeStrike);

    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr) return;

    mgr->phys_broadcast().mark_interesting(obj->ID());

    // Relayed so other peers see a discrete kick, not a smeared state correction.
    if (mgr->is_host() && sender != k_HSteamNetConnection_Invalid)
    {
        XrrWriter w;
        kick.write(w);
        mgr->send_rpc_all_except(sender, XrrMsgType::PHYS_IMPULSE, w.buf);
    }
}

void xrr_on_phys_impulse(u16 target_id, const Fvector& hit_pos,
                         const Fvector& dir, float impulse, u16 bone_id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active()) return;
    if (impulse < 0.01f) return;

    mgr->phys_broadcast().mark_interesting(target_id);

    XrrPhysImpulseWire kick;
    kick.target  = target_id;
    kick.pos     = hit_pos;
    kick.dir     = dir;
    kick.impulse = impulse;
    kick.bone    = bone_id;

    XrrWriter w;
    kick.write(w);

    if (mgr->is_host())
        mgr->send_rpc_all(XrrMsgType::PHYS_IMPULSE, w.buf);
    else
        mgr->send_to_host_reliable(XrrMsgType::PHYS_IMPULSE, w.buf);
}

void xrr_mark_phys_explosion(const Fvector& center, float radius)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host()) return;
    mgr->phys_broadcast().mark_explosion_area(center, radius);
}

void xrr_physics_sync_reset()
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (mgr)
        mgr->phys_broadcast().reset();
    xrr_tele_reset();
}

void xrr_send_join_physics_objects(HSteamNetConnection conn, u64 netid)
{
    if (!g_pGameLevel) return;
    const CALifeSimulator* alife = ai().get_alife();
    if (!alife) return;

    CObjectList& list = Level().Objects;
    const u32 n = list.o_count();

    XrrWriter w;
    u16 count = 0;
    size_t count_offset = w.buf.size();
    w.w_u16(0);  // placeholder

    for (u32 i = 0; i < n; ++i)
    {
        CObject* obj = list.o_get_by_iterator(i);
        if (!obj) continue;
        if (!is_physics_prop(obj)) continue;

        CPhysicsShellHolder* psh = smart_cast<CGameObject*>(obj)->cast_physics_shell_holder();
        CPHSynchronize* sync = psh->PHGetSyncItem(0);
        if (!sync) continue;

        SPHNetState st;
        sync->get_State(st);

        CSE_Abstract* se = alife->objects().object(obj->ID(), true);
        if (se && st.position.distance_to_sqr(se->o_Position) < DISPLACED_SQ)
            continue;

        if (w.buf.size() > XRR_BULK_CHUNK_BYTES - 40)
        {
            memcpy(w.buf.data() + count_offset, &count, 2);
            XrrRpcDispatcher::send_reliable(conn, XrrMsgType::JOIN_PHYS_OBJECTS, w.buf);

            w.buf.clear();
            count = 0;
            count_offset = w.buf.size();
            w.w_u16(0);
        }

        write_phys_entry(w, obj->ID(), st, /*is_settled=*/false);
        ++count;
    }

    if (count > 0)
    {
        memcpy(w.buf.data() + count_offset, &count, 2);
        XrrRpcDispatcher::send_reliable(conn, XrrMsgType::JOIN_PHYS_OBJECTS, w.buf);
    }

    Msg("[xrRazom] JOIN_PHYS_OBJECTS: %u entries -> peer %llu", count, netid);
}

void xrr_handle_join_phys_objects(XrrReader& rd)
{
    if (!g_pGameLevel) return;

    const u16 count = rd.r_u16();
    u16 applied = 0;

    for (u16 i = 0; i < count; ++i)
    {
        u16 object_id;
        SPHNetState st;
        if (!read_phys_entry(rd, object_id, st)) break;

        CObject* obj = resolve_object(object_id);
        if (!obj || !is_physics_prop(obj)) continue;

        CPhysicsShellHolder* psh = smart_cast<CGameObject*>(obj)->cast_physics_shell_holder();
        CPHSynchronize* sync = psh->PHGetSyncItem(0);
        if (!sync) continue;

        st.enabled = true;
        sync->set_State(st);

        Fmatrix m;
        m.mk_xform(st.quaternion, st.position);
        psh->XFORM().set(m);

        // Keyed by peer-local id, as in the bulk handler.
        if (XrrNetManager* mgr = XrrNetManager::get())
            mgr->phys_broadcast().push_kinematic_snapshot(
                static_cast<u16>(obj->ID()), st.position, st.quaternion,
                psh->PPhysicsShell());

        ++applied;
    }

    Msg("[xrRazom] JOIN_PHYS_OBJECTS: %u/%u applied", applied, count);
}

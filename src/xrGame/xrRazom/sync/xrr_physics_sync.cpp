#include "stdafx.h"
#include "pch_script.h"
#include "xrr_physics_sync.h"
#include "xrr_mirror_map.h"       // xrr_resolve_host_id
#include "xrr_telekinesis_sync.h"
#include "../core/xrr_perf_stats.h"
#include "xrr_world_items.h"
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
#include "PhysicObject.h"  // CPhysicObject::get_door_vectors — door detection
#include "../../xrServerEntities/PHSynchronize.h"
#include "../../xrphysics/PhysicsShell.h"
#include "../../xrphysics/PHObject.h"  // CPHObject::activate/is_active for contact-wake
#include "../../xrphysics/ExtendedGeom.h"
#include "../../xrphysics/IPhysicsShellHolder.h"
#include "../../xrphysics/PHCharacter.h"
#include "../../xrphysics/PhysicsCommon.h"  // fixed_step (impulse → force conversion)
#include "../../3rd party/ode/include/ode/objects.h"
#include "../../3rd party/ode/include/ode/mass.h"
#include "PHMovementControl.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "xrServer_Objects_ALife.h"
#include "ai_space.h"

// ── Wire format constants ──────────────────────────────────────────────────

static constexpr u8  FLAG_ENABLED     = 0x01;
static constexpr u8  FLAG_HAS_LINVEL  = 0x02;
static constexpr u8  FLAG_HAS_ANGVEL  = 0x04;
static constexpr u8  FLAG_SETTLED     = 0x08;  // host-authoritative settled keep-alive — peer must hard-snap

static constexpr float VEL_Q16_MIN    = -32.f;
static constexpr float VEL_Q16_MAX    =  32.f;
static constexpr float AVEL_Q16_MIN   = -32.f;
static constexpr float AVEL_Q16_MAX   =  32.f;

// ── Thresholds ─────────────────────────────────────────────────────────────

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

// Distance-band broadcast — peer's barrel body is kinematic and driven
// entirely by these state broadcasts, so closer objects need higher rate to
// look fluid.  Matches the AI broadcast pattern in xrr_ai_broadcast.cpp.
static constexpr float PHYS_BAND_NEAR_SQ    = 10.f * 10.f;
static constexpr float PHYS_BAND_MID_SQ     = 25.f * 25.f;
static constexpr float PHYS_BAND_FAR_SQ     = 50.f * 50.f;

// Outer emit cap — gates the broadcast loop so PHYS_SKIP_* counts are in
// 60 Hz ticks regardless of host FPS.  NEAR-band emits never exceed 60 Hz.
static constexpr u32   EMIT_PERIOD_MS       = 16;   // ~60 Hz

static constexpr u32   PHYS_SKIP_NEAR       = 1;    // every tick  (~60 Hz)
static constexpr u32   PHYS_SKIP_MID        = 3;    // ~20 Hz
static constexpr u32   PHYS_SKIP_FAR        = 8;    // ~7.5 Hz
static constexpr u32   PHYS_SKIP_VERY_FAR   = 20;   // ~3 Hz

static constexpr u32   PHYS_AMORT_CAP       = 16;   // max entries written per host frame

// Settled keep-alive cadence (consumed by the settled branch in on_host_tick
// and by the dormant short-circuit ahead of it).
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

// ── Helpers ────────────────────────────────────────────────────────────────

static bool is_physics_prop(CObject* obj)
{
    CGameObject* go = smart_cast<CGameObject*>(obj);
    if (!go) return false;
    if (smart_cast<CEntity*>(obj)) return false;
    // Generic world items (dropped weapons / ammo / food) ride this kinematic
    // sync now: while in motion they replicate via PHYS_STATE_BULK exactly like
    // barrels / crates, and the host drops them from tracking on settle (see
    // on_host_tick) so resting loot costs nothing.  CExplosiveItem (barrels /
    // fuelcans) and thrown CMissile grenades still pass too.  Artefacts are the
    // one CInventoryItem class excluded — they own their own sync channel, so a
    // dropped / thrown artefact must NOT leak onto this one.
    if (smart_cast<CArtefact*>(obj)) return false;
    CPhysicsShellHolder* psh = go->cast_physics_shell_holder();
    if (!psh || !psh->PPhysicsShell()) return false;
    // Active shell only.  Items carried in an inventory have no shell, and a
    // held grenade's shell activates only on the thrown m_fake_missile — so
    // this leaves just free-standing world objects.
    if (!psh->PPhysicsShell()->isActive()) return false;
    if (psh->PHGetSyncItemsNumber() == 0) return false;
    // Doors run a deterministic xr_logic state machine that BOTH host and peer
    // simulate locally; we replicate the logic section (DOOR_STATE / the join-time
    // door path), not the transform.  Excluding them from this kinematic physics-prop
    // sync keeps the peer's door shell ENABLED, so action_door:open_door/close_door's
    // joint forces actually move it — otherwise the bulk handler Disables the shell and
    // the door welds wherever it spawned ("door stuck slightly open" / host action not
    // mirrored).  get_door_vectors() is the structural door test (false unless the
    // visual has a real "door" joint); it early-outs cheaply for plain debris props.
    if (CPhysicObject* po = smart_cast<CPhysicObject*>(obj))
    {
        Fvector door_closed, door_open;
        if (po->Visual() && po->get_door_vectors(door_closed, door_open))
            return false;
    }
    return true;
}

// A loose pickupable (dropped weapon / ammo / food) — the items that used to be
// frozen-on-settle and now ride the kinematic physics sync while in motion.
// Distinguished from barrels (CExplosiveItem), thrown grenades (CMissile) and
// crates / debris (CPhysicObject — not a CInventoryItem): those keep the settled
// keep-alive because players stand on / interact with them.  Artefacts never
// reach here (is_physics_prop excludes them).  Used by on_host_tick to drop a
// settled loose item from m_tracked instead of keep-alive'ing it forever.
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

// Fills `out` with the local actor's position followed by every connected
// peer dummy's position, in one pass.  Returns false (and leaves `out`
// untouched) when there is no local actor — caller should early-return so
// downstream proximity checks don't see an empty player set.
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

// Per-tick scaffolds for on_host_tick, file-scope so their capacity survives
// across the 60 Hz ticks instead of reallocating each one. Rebuilt from scratch
// every tick; reset() releases them.
namespace
{
    struct Eligible { u16 id; PhysSyncEntry* entry; SPHNetState st; bool settled; };
}
static xr_vector<Eligible> s_tick_eligible;
static xr_vector<u16>      s_tick_to_erase;
static xr_vector<Fvector>  s_tick_players;
static XrrWriter           s_tick_writer;

// ── Character-on-prop detection ──────────────────────────────────────────────
//
// Drift correction + settled snap must not move a prop while a character is
// standing on it — otherwise the prop shifts under their feet and they fall /
// ragdoll.  Same bbox-based "above + within xz footprint" check the kick path
// uses to suppress self-pushes (journey doc §9.7), but applied across ALL
// known characters on this side (own actor + every peer/host proxy).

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

// Takes the cached `players` vector (actor + every peer dummy) for symmetry
// with is_character_near.  Callers should reuse the same vector that was
// gathered once per on_host_tick via get_player_positions().
static bool is_character_on_top(CObject* prop, const xr_vector<Fvector>& players)
{
    if (!prop) return false;
    for (const Fvector& p : players)
        if (character_above_bbox(prop, p))
            return true;
    return false;
}

// Uses the cached `players` vector gathered once per on_host_tick via
// get_player_positions() — contains the host actor + every connected peer
// dummy.  Avoids per-call iteration over the dummy host ids + net_Find,
// and correctly handles 3+ peer sessions (the prior single-peer cache
// short-circuited after the first dummy).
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

// ── Wire write / read helpers ──────────────────────────────────────────────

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
    w.w_f32(st.position.x);
    w.w_f32(st.position.y);
    w.w_f32(st.position.z);
    w.w_float_q8(st.quaternion.x, -1.f, 1.f);
    w.w_float_q8(st.quaternion.y, -1.f, 1.f);
    w.w_float_q8(st.quaternion.z, -1.f, 1.f);
    w.w_float_q8(st.quaternion.w, -1.f, 1.f);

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

// FLAG_SETTLED is still written by the host (keep-alive cadence marker) but
// carries no receiver-side meaning under the kinematic-playback model — the
// flags byte is parsed, the bit ignored.
static bool read_phys_entry(XrrReader& rd, u16& out_id, SPHNetState& st)
{
    out_id = rd.r_u16();
    u8 flags = rd.r_u8();
    st.position.x = rd.r_f32();
    st.position.y = rd.r_f32();
    st.position.z = rd.r_f32();
    st.quaternion.x = rd.r_float_q8(-1.f, 1.f);
    st.quaternion.y = rd.r_float_q8(-1.f, 1.f);
    st.quaternion.z = rd.r_float_q8(-1.f, 1.f);
    st.quaternion.w = rd.r_float_q8(-1.f, 1.f);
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

// ── XrrPhysBroadcast ───────────────────────────────────────────────────────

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

// ── Snapshot interpolation (peer-side kinematic prop sync) ────────────────
//
// Each PHYS_STATE_BULK broadcast pushes a snapshot here; per-frame in
// on_peer_tick we lerp between the two most recent snapshots at
// (now - INTERP_DELAY_MS).  Peer renders ~100 ms behind real-time but
// motion is smooth — discrete broadcast snaps and host's ODE micro-jitter
// no longer produce single-frame teleports.

static constexpr u32 INTERP_DELAY_MS = 100;

// Tracks props that have already had ODE auto-disable cleared by the
// proxy contact callback, so the dBodySetAutoDisableFlag call is one-shot
// per prop.  Cleared on reset / on_object_destroyed / the kinematic-interp
// pickup purge so level transitions and item churn don't leave stale IDs
// blocking the one-shot.
static xr_set<u16> g_proxy_autodisable_off;

// Option C (no-op churn skip): when the freshly interpolated transform is
// within this epsilon of the one we last wrote, skip the set_State/XFORM
// re-apply.  On a settled host box prev==curr snapshots so the lerp is
// bit-stable and every frame is a no-op teleport — exactly what slides a
// rider standing on it (each teleport moves the surface under feet the
// disabled body can't carry).  2 mm / ~0.7deg is below perceptible motion but
// well above float/quantization noise, so a genuinely moving prop still
// applies every frame.
static constexpr float KIN_NOOP_POS_EPS_SQ = 0.002f * 0.002f;  // 2 mm
static constexpr float KIN_NOOP_QUAT_DOT   = 0.99998f;         // ~0.7 deg

void XrrPhysBroadcast::push_kinematic_snapshot(u16 id, const Fvector& pos,
                                                const Fquaternion& quat,
                                                CPhysicsShell* shell)
{
    auto& s = m_kin_snapshots[id];
    // Shift prev <- curr
    s.prev_ms   = s.curr_ms;
    s.prev_pos  = s.curr_pos;
    s.prev_quat = s.curr_quat;
    // Store new as curr
    s.curr_ms   = Device.dwTimeGlobal;
    s.curr_pos  = pos;
    s.curr_quat = quat;
    // Promote to has_prev once second snapshot arrives
    if (!s.has_prev && s.prev_ms != 0)
        s.has_prev = true;

    // Track which props are host-mirror-driven (so xrr_is_peer_kinematic_prop
    // can gate damage decisions). INVARIANT: never override the body's mass or
    // gravity — with natural masses the peer's actor↔prop contact constraint
    // clamps peer.actor.linear_vel to a realistic value, which ships to the
    // host and keeps contact velocity low (vanilla MP's "peer ships already-
    // constraint-clamped velocity" model; an artificial-mass prop collapses
    // that vel to 0 and the host body then ramps unobstructed → fracture-grade
    // collision damage). apply_kinematic_interp hard-sets body position each
    // tick, so local prop motion between sets stays visually suppressed.
    // shell->Disable is a no-op in xRay's ODE (util.cpp:314-319) but signals intent.
    if (shell && m_body_disabled.insert(id).second)
    {
        shell->Disable();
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

        // Self-heal on pickup: snapshots are only ever pushed for objects that
        // passed is_physics_prop, so failing it now means the object was picked
        // up (shell destroyed on inventory attach) or despawned without the
        // destroy hook firing.  Purge the kinematic state — a stale
        // m_body_disabled entry would defeat push_kinematic_snapshot's one-shot
        // Disable() on re-drop and wrongly flag the locally-simulated item as a
        // host-driven kinematic prop (xrr_is_peer_kinematic_prop).  Critical now
        // that loose world items — which churn through pickup constantly — ride
        // this channel.  If the host streams the object again, the state is
        // rebuilt from scratch by the bulk handler.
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

        // Compute lerp t in [0, 1]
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

        // ── Δ of this frame's interpolated transform vs the last we WROTE ──
        // Drives Option C's no-op skip below.  Checked here, ahead of the
        // smart_cast/cast_physics_shell_holder/PHGetSyncItem resolution chain,
        // so a settled prop's per-frame cost is just the lerp + this compare.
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

        // Option C (strict win): the interpolated transform hasn't meaningfully
        // moved since we last wrote it — skip the set_State/XFORM re-apply so a
        // settled prop stops teleporting under a rider's feet every frame.  The
        // body is disabled, so nothing else perturbs it between our writes; the
        // last-written transform stays valid.
        if (within_eps)
            continue;

        // Resolve shell (obj already validated by the purge check above)
        CGameObject* go = smart_cast<CGameObject*>(obj);
        if (!go) continue;
        CPhysicsShellHolder* psh = go->cast_physics_shell_holder();
        if (!psh) continue;
        CPhysicsShell* shell = psh->PPhysicsShell();
        if (!shell || !shell->isActive()) continue;

        CPHSynchronize* sync = psh->PHGetSyncItem(0);
        if (!sync) continue;

        // Apply via sync->set_State, NOT shell->SetGlTransformDynamic.
        // Why: host's broadcast uses sync->get_State which returns COM-space
        // position (raw dBodyGetPosition, no mass-center offset applied).
        // shell->SetGlTransformDynamic interprets its input matrix as bone-
        // space — it compares to GetGlobalTransformDynamic which DOES apply
        // MulB43InverceLocalForm — so feeding a COM-space matrix produces a
        // delta offset by m_mass_center.  Result: peer's body ends up at
        // (TRUE_COM + m_mass_center) → visible float of ~mass_center.y above
        // host's authoritative position (typically 15-20 cm for a box with
        // bone at base + visual extending up).  sync->set_State routes
        // through SetGlobalPositionDynamic which writes dBodySetPosition
        // directly with COM-space input — matches what we transmit.
        // Derive linear velocity from the snapshot delta. INVARIANT: never
        // set linear_vel = 0 here — the actor's contact constraint must see
        // the prop moving at its actual trajectory rate, or the clamped
        // actor velocity ships to the host as ~0 and the host body then
        // ramps unobstructed into fracture-grade contact damage.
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
        sync->set_State(state);

        // Derive XFORM via InterpolateGlobalTransform (bone-space, applies
        // MulB43InverceLocalForm) so rendering matches the body+mesh layout.
        // This is what CPhysicObject::UpdateCL does in the normal ODE-driven
        // path; doing it here ensures XFORM is current even if Update doesn't
        // fire this frame.
        Fmatrix bone_xform;
        shell->InterpolateGlobalTransform(&bone_xform);
        psh->XFORM().set(bone_xform);

        // Record what we actually wrote — Option C compares against this next
        // frame to decide whether the re-apply is a no-op.
        s.applied_pos  = pos;
        s.applied_quat = quat;
        s.has_applied  = true;
    }
}

// Queues the area for drain_pending_explosions() instead of walking
// Level().Objects here — a grenade volley calls this N times in one frame,
// and a naive per-call walk stacks N full passes on top of each other.
void XrrPhysBroadcast::mark_explosion_area(const Fvector& center, float radius)
{
    if (!g_pGameLevel) return;
    m_pending_explosions.push_back({ center, radius * radius });
}

// One Level().Objects walk per host emit tick, testing every object against
// ALL centers queued since the last drain (instead of one walk per queued
// call).  Runs before the eligible-list build in on_host_tick, so a mark
// from this tick's mark_explosion_area() calls still makes this tick's
// broadcast — same ≤1-tick latency as the old immediate walk.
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
    // Peer-side kinematic state MUST be purged here too — u16 ids recycle, so a
    // stale m_body_disabled entry would (a) wrongly flag a later object as a
    // host-authoritative kinematic prop (suppressing its collision damage via
    // xrr_is_peer_kinematic_prop) and (b) defeat push_kinematic_snapshot's
    // one-shot Disable() guard for the reused id.  Critical now that loose world
    // items — which churn constantly through pickup — ride this channel.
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

// When the proxy's character body contacts a physics prop, wake the prop's
// ODE body — CPHDisablingFull puts it to sleep after L2frames=64 steps
// (≈ 0.85s of low motion).  Without waking, contacts keep firing but the
// body doesn't integrate.  Momentum transfer itself is the contact solver's
// job (the avatar's native NET_A/CrPr pipeline supplies real
// control_force-driven velocity — see CXrrPeerAvatar::apply_player_state).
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

    // Two wakeable targets: physics props, and corpse ragdolls the proxy can now
    // collide with (SetCollideDeadBodies on the proxy character re-enables the
    // engine's dead-body gate for it). The proxy's custom object-contact callback
    // replaced the engine default that auto-wakes a settled dynamic body, so we do
    // the wake here — otherwise the proxy contacts a sleeping corpse but the push
    // never integrates (corpse stays put → CORPSE_POSE never re-streams).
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

    // Wake the prop — full multi-layer attack on the engine's three
    // independent disable layers, because each "one is enough" attempt has
    // failed in practice:
    //   - dBodySetAutoDisableFlag(0) defeats ODE's own velocity-based sleep
    //     (one-shot per prop; cleared on session reset).
    //   - shell->Enable() calls each element's Enable (→ shell EnableObject
    //     + dBodyEnable) AND the splitter Activate, which the engine's
    //     NearCallback uses when it auto-wakes a settled prop via
    //     obj2->EnableObject(obj1).  More thorough than our manual
    //     activate+enable pair.
    //
    // Corpses SKIP the permanent auto-disable-off (props keep it): the corpse
    // stream needs ODE to re-sleep the ragdoll after the push so it can emit its
    // one SETTLED frame and go dormant. We wake it only while contact continues.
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

    // Mirror push-assist removed: the avatar's native NET_A/CrPr pipeline now
    // gives the peer body real control_force-driven velocity, so ODE's
    // natural contact response transfers momentum to the prop on its
    // own.  The pre-lift assist (dBodyAddForce on the prop) compensated for
    // the old per-frame SetPosition resetting penetration, but layered on
    // top of natural contact it double-counts — driving the prop into the
    // ground hard enough for its collision_damage bones to register
    // fracture-grade E_NL on the floor contact.  Adopt vanilla MP physics:
    // momentum transfer is the contact solver's job, not ours.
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

// ── Host tick: contact-push kicks + per-frame state broadcast ─────────────
//
// Two responsibilities:
//   1. Detect host's own contact push and fire kicks to all peers (symmetric
//      to on_peer_tick).  This is how host's pushes reach the peer.
//   2. Broadcast PHYS_STATE_BULK at distance-tiered rate.  Peer's barrels are
//      kinematic (body disabled on receive); their position is driven *only*
//      by these state broadcasts, so NEAR-band needs per-frame cadence to
//      look fluid.
//
// Settle/change detection runs at 10 Hz, proximity scan at 1 Hz.
void XrrPhysBroadcast::on_host_tick(u32 dt_ms, XrrNetManager* mgr)
{
    if (!g_pGameLevel) return;

    // 60 Hz cap on the broadcast loop.  m_tick advances at this rate, so
    // PHYS_SKIP_* counts are 60 Hz ticks regardless of host FPS; NEAR-band
    // emits ceiling at ~60 Hz instead of running unbounded at host frame rate.
    m_emit_accum += dt_ms;
    if (m_emit_accum < EMIT_PERIOD_MS) return;
    m_emit_accum -= EMIT_PERIOD_MS;

    ++m_tick;

    // Drain queued mark_explosion_area() calls before the eligible-list build
    // below, so props marked this tick still ship in this tick's broadcast.
    drain_pending_explosions();

    // Host-authoritative kinematic model: host's actor and peer avatars push
    // host's props via natural ODE contact (filters disabled in Actor.cpp —
    // the peer avatar is a CActor-derived class so it inherits this natively,
    // no xrRazom-specific setup needed); the state reaches peers through
    // PHYS_STATE_BULK.

    xr_vector<Fvector>& players = s_tick_players;   // cleared by get_player_positions
    if (!get_player_positions(mgr, players))
        return;

    const u32 now = Device.dwTimeGlobal;

    // 10 Hz housekeeping accumulator: settle/change detection on tracked entries.
    m_housekeep_accum += dt_ms;
    const bool do_housekeep = m_housekeep_accum >= HOUSEKEEP_PERIOD_MS;
    if (do_housekeep) m_housekeep_accum -= HOUSEKEEP_PERIOD_MS;

    // Proximity discovery: amortized cursor over Level().Objects (plan 3).
    // Was a full o_count() walk once per second — thousands of objects and
    // their smart_cast chains landing in ONE frame. Now a chunk per 60 Hz emit
    // tick (a full pass still completes in well under the old 1 s latency),
    // and the tests run cheapest-first so the distance cull rejects the far
    // majority before any dynamic_cast. Objects missed by list churn mid-pass
    // are caught on the next pass — same discovery SLA as before.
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

                // Re-check settled objects: did they move from where they settled?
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

                if (!is_physics_prop(obj)) continue;   // cast chain LAST (plan 3)

                mark_interesting(id);
                ++xrr_stats().phys_scan_added;
            }
        }
    }

    // 1 Hz: telekinesis-grabbed props stay eagerly tracked (was part of the
    // old scan block; keeps its own cadence).
    m_scan_accum += dt_ms;
    if (m_scan_accum >= SCAN_PERIOD_MS)
    {
        m_scan_accum -= SCAN_PERIOD_MS;
        xrr_tele_mark_grabbed_interesting(mgr);
    }

    // ── Build eligible list: walk m_tracked, filter, settle, delta-check ──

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

        // Classification cache (plan 4D): the immutable cast chain re-runs only
        // when the pointer changed (id recycled / object recreated); the dynamic
        // part — shell present + active + sync item — is verified every tick,
        // matching the old is_physics_prop-per-tick gate.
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

        // Dormant short-circuit (plan 81 W8): a sleeping shell cannot move, so
        // the state read and every gate below could only re-confirm the resting
        // pose. Skip until the settled keep-alive could actually be due — the
        // bound mirrors the settled branch's own intervals. Housekeeping ticks
        // still run the full pass, and a host push re-enables the shell,
        // disarming this gate the same tick. Cull/grace consequently advance at
        // the keep-alive cadence: a far dormant prop's skip bound equals GRACE_MS,
        // so its erase can lag up to ~2x GRACE_MS — later cleanup of an entry that
        // by definition cannot move, not a state divergence.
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

        // Settle/change detection at 10 Hz, decoupled from broadcast rate so
        // the 3 cm POS_DELTA_SQ threshold isn't beaten by single-frame motion.
        if (do_housekeep)
        {
            float scan_d_sq = entry.last_scan_pos.distance_to_sqr(st.position);
            entry.last_scan_pos = st.position;
            if (scan_d_sq > POS_DELTA_SQ)
                entry.last_changed_ms = now;

            if (!tele_grabbed && now - entry.last_changed_ms > SETTLE_MS)
                m_settled[id] = obj->Position();  // record but keep in m_tracked for keep-alive
        }

        // "Settled" = host's barrel hasn't moved > 3 cm for SETTLE_MS.  Don't
        // erase from m_tracked: peer's barrel may still be displaced (ODE
        // non-determinism), and drift correction needs a live signal to
        // converge against.  Emit at SETTLED_REBROADCAST_MS (low) rate,
        // bypassing the delta gate so the unchanged state still ships.
        const bool is_settled = !tele_grabbed
            && now - entry.last_changed_ms > SETTLE_MS;

        // Distance-band skip: is this object due to emit this frame?
        const u32 skip = phys_skip_for_dist_sq(d_sq);
        if (skip > 1 && entry.last_sent_frame != 0
            && m_tick - entry.last_sent_frame < skip)
            continue;

        if (is_settled)
        {
            if (entry.generic)
            {
                // Loose loot doesn't need the drift-correction keep-alive props
                // get — nobody stands on a dropped can, and the world-item
                // channel already owns its spawn placement.  So once it settles,
                // emit the final resting pose a few times (the stream is
                // unreliable and the amortized-emit cap can skip a write, so a
                // single send could be lost right when a blast settles a swarm
                // of items), then drop it from tracking.  This is the
                // freeze-on-settle replacement: a settled item then costs
                // nothing, stays pickable, and rests at the host pose.  The
                // 1 Hz scan re-adds it only if it's displaced >
                // SETTLED_DISPLACED_SQ again (kicked / caught in a blast).
                // settled_emit_count is bumped in the emit loop below — only
                // writes that actually shipped count toward retirement.
                if (entry.settled_emit_count >= SETTLED_ITEM_FINAL_EMITS)
                {
                    to_erase.push_back(id);
                    continue;
                }
                if (entry.last_settled_emit_ms != 0
                    && now - entry.last_settled_emit_ms < SETTLED_ITEM_REEMIT_MS)
                    continue;
                entry.last_settled_emit_ms = now;
                // Fall through: emit the (unchanged) resting pose; skip delta gate.
            }
            else
            {
                // Barrels / crates / thrown grenades: keep-alive throttle — drop
                // everything but the periodic re-send.  Tighter cadence when a
                // character is near (≤3 m): the prop could be the target of an
                // imminent push/jump, so we want it sub-cm aligned at the moment
                // of interaction.  Far-away settled props tick at the cheap 3 s
                // cadence.
                const u32 interval = is_character_near(obj, 3.f, players)
                    ? SETTLED_REBROADCAST_NEAR_MS
                    : SETTLED_REBROADCAST_FAR_MS;
                if (entry.last_settled_emit_ms != 0
                    && now - entry.last_settled_emit_ms < interval)
                    continue;
                entry.last_settled_emit_ms = now;
                // Fall through and emit the (unchanged) state; skip delta gate.
            }
        }
        else
        {
            // Delta check — nothing to say if state hasn't moved enough.
            float pos_d_sq = entry.last_sent_pos.distance_to_sqr(st.position);
            float qdot = entry.last_sent_qx * st.quaternion.x
                       + entry.last_sent_qy * st.quaternion.y
                       + entry.last_sent_qz * st.quaternion.z
                       + entry.last_sent_qw * st.quaternion.w;
            if (qdot < 0.f) qdot = -qdot;

            if (pos_d_sq < POS_DELTA_SQ && qdot > QUAT_DOT_THRESHOLD)
                continue;

            // Object is active again — clear the settled emit state so a
            // future re-settle starts the keep-alive / retire cycle fresh.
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

    // ── Amortized emit with round-robin cursor ───────────────────────────
    //
    // Cap entries per frame so a swarm of explosion-displaced objects can't
    // stall the host frame.  Cursor wraps so objects skipped this frame get
    // priority next frame.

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

        // Count only settled-pose writes that actually shipped — the filter
        // loop can't know whether the amort cap will skip this entry, and the
        // item-retire path above requires SETTLED_ITEM_FINAL_EMITS real sends.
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
    // Host-authoritative kinematic: apply_kinematic_interp drives all prop
    // bodies on the peer from the host-broadcast snapshot stream in
    // m_kin_snapshots. Bodies are one-shot-Disabled by push_kinematic_snapshot
    // so local ODE never fights the playback; the geom transform is stomped
    // every frame from the lerp between prev/curr snapshots at
    // (now - INTERP_DELAY_MS).
    apply_kinematic_interp();
}

// ── Peer handler: PHYS_STATE_BULK — buffer for interpolation ────────────
//
// Peer's physics props are host-authoritative.  Each broadcast is buffered
// (push_kinematic_snapshot) but NOT applied immediately — apply_kinematic_interp
// runs per frame in on_peer_tick and lerps between the two most recent
// snapshots at (now - INTERP_DELAY_MS), so peer renders ~100 ms behind real
// time but smoothly.  Direct per-broadcast application caused single-frame
// teleports from host's ODE micro-jitter + ODE penetration push-up.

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

        // Host-authoritative kinematic: hand the host-broadcast state to
        // push_kinematic_snapshot. It records prev/curr for
        // apply_kinematic_interp (called per peer tick) and one-shot
        // Disable()s the prop's body so peer-side ODE never fights the
        // playback — only one simulation is authoritative; the peer just
        // plays it back.
        XrrNetManager* mgr = XrrNetManager::get();
        if (!mgr) continue;
        // Key the snapshot map by PEER-LOCAL id (obj->ID()), not the wire
        // host id.  apply_kinematic_interp looks up entities via
        // Level().Objects.net_Find on the map key directly — for mirror
        // entries (host_id != local_id) keying by host_id silently fails
        // the lookup and the mirror stays static.  is_body_disabled is
        // also queried by local_id (CPHCollisionDamageReceiver gating).
        const u16 local_id = static_cast<u16>(obj->ID());
        mgr->phys_broadcast().push_kinematic_snapshot(
            local_id, host_st.position, host_st.quaternion, shell);
    }
}

// ── Handler: PHYS_IMPULSE — apply replicated impulse ─────────────────────
//
// Single path: every inbound impulse (shots, explosions, contact-push kicks)
// goes through shell->applyHit.  When the host receives a kick from a peer,
// it relays the same impulse to all OTHER peers — without the relay, those
// peers would only see the kick's effect via the PHYS_STATE_BULK heartbeat,
// i.e. as a smeared state correction instead of a discrete kick.  With the
// relay, every player in the session applies the same impulse on their own
// ODE, matching the smooth feel of direct host↔peer pushes.

void xrr_handle_phys_impulse(XrrReader& rd, HSteamNetConnection sender)
{
    if (!g_pGameLevel) return;

    const u16 wire_target = rd.r_u16();
    Fvector field_pos, field_dir;
    field_pos.x = rd.r_f32(); field_pos.y = rd.r_f32(); field_pos.z = rd.r_f32();
    field_dir.x = rd.r_f32(); field_dir.y = rd.r_f32(); field_dir.z = rd.r_f32();
    const float impulse = rd.r_f32();
    const u16 bone_id   = rd.r_u16();

    CObject* obj = resolve_object(wire_target);
    if (!obj || !is_physics_prop(obj)) return;

    CPhysicsShellHolder* psh = smart_cast<CGameObject*>(obj)->cast_physics_shell_holder();
    CPhysicsShell* shell = psh->PPhysicsShell();
    if (!shell) return;

    shell->applyHit(field_pos, field_dir, impulse, bone_id, ALife::eHitTypeStrike);

    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr) return;

    mgr->phys_broadcast().mark_interesting(obj->ID());

    // Host relays peer kicks to all other peers — keeps the wire_target as-is
    // (it's the host-canonical id, which names the same entity on every peer).
    if (mgr->is_host() && sender != k_HSteamNetConnection_Invalid)
    {
        XrrWriter w;
        w.w_u16(wire_target);
        w.w_f32(field_pos.x); w.w_f32(field_pos.y); w.w_f32(field_pos.z);
        w.w_f32(field_dir.x); w.w_f32(field_dir.y); w.w_f32(field_dir.z);
        w.w_f32(impulse);
        w.w_u16(bone_id);
        mgr->send_rpc_all_except(sender, XrrMsgType::PHYS_IMPULSE, w.buf);
    }
}

// ── Bridge: replicate impulse bidirectionally ─────────────────────────────

void xrr_on_phys_impulse(u16 target_id, const Fvector& hit_pos,
                         const Fvector& dir, float impulse, u16 bone_id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active()) return;
    if (impulse < 0.01f) return;

    mgr->phys_broadcast().mark_interesting(target_id);

    XrrWriter w;
    w.w_u16(target_id);   // host-canonical by adoption, both roles
    w.w_f32(hit_pos.x); w.w_f32(hit_pos.y); w.w_f32(hit_pos.z);
    w.w_f32(dir.x);     w.w_f32(dir.y);     w.w_f32(dir.z);
    w.w_f32(impulse);
    w.w_u16(bone_id);

    if (mgr->is_host())
        mgr->send_rpc_all(XrrMsgType::PHYS_IMPULSE, w.buf);
    else
        mgr->send_to_host_reliable(XrrMsgType::PHYS_IMPULSE, w.buf);
}

// ── Bridge: mark explosion area ────────────────────────────────────────────

void xrr_mark_phys_explosion(const Fvector& center, float radius)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host()) return;
    mgr->phys_broadcast().mark_explosion_area(center, radius);
}

// ── Reset (level transition) ───────────────────────────────────────────────

void xrr_physics_sync_reset()
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (mgr)
        mgr->phys_broadcast().reset();
    xrr_tele_reset();
}

// ── Join-time bulk ─────────────────────────────────────────────────────────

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

// ── Peer handler: JOIN_PHYS_OBJECTS ────────────────────────────────────────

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

        // PHASE-1 PIVOT: seed the kinematic-interp pipeline so the body
        // gets Disable()d immediately (preventing peer ODE from drifting
        // the prop before the first PHYS_STATE_BULK arrives) and a first
        // snapshot exists in m_kin_snapshots for apply_kinematic_interp
        // to lerp toward once the second broadcast lands.
        // Key by PEER-LOCAL id (obj->ID()), not the wire host id — see
        // xrr_handle_phys_state_bulk for the rationale.
        if (XrrNetManager* mgr = XrrNetManager::get())
            mgr->phys_broadcast().push_kinematic_snapshot(
                static_cast<u16>(obj->ID()), st.position, st.quaternion,
                psh->PPhysicsShell());

        ++applied;
    }

    Msg("[xrRazom] JOIN_PHYS_OBJECTS: %u/%u applied", applied, count);
}

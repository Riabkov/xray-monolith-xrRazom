#include "stdafx.h"
#include "pch_script.h"
#include "xrr_vehicle_sync.h"
#include "xrr_physics_sync.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_net_rpc.h"
#include "../net/xrr_dispatch_ctx.h"
#include "../net/xrr_host_clock.h"
#include "../player/xrr_peer_avatar.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_engine_bridge.h"
#include "../core/xrr_lifetime.h"
#include "Level.h"
#include "Actor.h"
#include "Car.h"
#include "ai_space.h"
#include "script_engine.h"
#include "script_game_object.h"
#include "game_graph.h"
#include "level_graph.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "xrServer_Objects_ALife.h"
#include "../../xrphysics/PhysicsShell.h"
#include "../../xrphysics/geometry.h"
#include "../../3rd party/ode/include/ode/objects.h"

static constexpr u16 NO_CAR = u16(-1);

// Host → claimant only: it may not sit in that car, and nobody is named as holding it.
static constexpr u64 SEAT_REFUSED = u64(-1);

// VEHICLE_STATE flags
static constexpr u8 VF_ENGINE     = 0x01;
static constexpr u8 VF_LIGHTS     = 0x02;
static constexpr u8 VF_STEER_L    = 0x04;
static constexpr u8 VF_STEER_R    = 0x08;
static constexpr u8 VF_SETTLED    = 0x10;  // a keep-alive or final pose: never a send-interval sample
static constexpr u8 VF_EDGE       = 0x20;  // sent and relayed reliably, never dropped as stale
static constexpr u8 VF_EDGE_BITS  = VF_ENGINE | VF_LIGHTS;
static constexpr u8 VF_STATE_BITS = VF_ENGINE | VF_LIGHTS | VF_STEER_L | VF_STEER_R;

static constexpr size_t STATE_STAMP_OFFSET = 1 + 2;  // type byte, car id

static constexpr u32   SEND_PERIOD_MS = 33;
static constexpr u32   KEEPALIVE_MS   = 500;
static constexpr u32   HOUSEKEEP_MS   = 100;
static constexpr u8    FINAL_EMITS    = 3;
static constexpr u32   STALE_MS       = 1000;
static constexpr u32   PENDING_MS     = 10000;
static constexpr float POS_DELTA_SQ   = 0.03f * 0.03f;
static constexpr float QUAT_DOT_MIN   = 0.9998f;
static constexpr float MAX_SPEED      = 60.f;
static constexpr float STEER_EPS      = 0.005f;  // rad
static constexpr int   RPM_STEP       = 6;       // of 255: a smaller drift waits for the pose stream

static constexpr u32 CB_NC_STATIC = 1 << 1;  // CPHCollideValidator::cbNCStatic

struct SeatRef
{
    u16 car;
    u8  seat;  // 0 = the driver's
};

struct VehicleLevelState
{
    // Remote player netid → the seat its avatar should sit in.
    xr_hash_map<u64, SeatRef> wanted;
    // The last tick left an avatar seated: with wanted empty too, a tick has nothing to do.
    bool any_seated = false;
    u32  housekeep_accum = 0;
};
static XrrPerLevel<VehicleLevelState> s_level;

struct PeerVehicleLevelState
{
    // A refused seat the local actor still holds; the tick retries the eject.
    SeatRef must_leave{ NO_CAR, 0 };
    bool    damage_mismatch_logged = false;
};
static XrrPerLevel<PeerVehicleLevelState> s_peer_level;

// A frozen part's bone transform in the chassis frame, as freeze found it.
struct PartRef
{
    CPhysicsElement* el{ nullptr };    // compared, never dereferenced: a split may have freed it
    dBodyID          body{ nullptr };
    Fmatrix          in_root;
    bool             wheel{ false };
};

// The local actor's passenger seat as of the last save. Outlives the transition's own reset: the
// reattach that reads it comes after.
static SeatRef s_saved_seat{ NO_CAR, 0 };

// One car's motion. Lives from the car's spawn to its destroy, or from earlier on a
// joiner whose join state named a car not spawned there yet.
struct VehicleNet
{
    bool spawned{ false };
    u32  heard_ms{ 0 };                   // local time of the newest state taken

    // Replay: this copy is frozen and follows another machine's stream.
    bool           kinematic{ false };
    bool           we_froze{ false };     // false: a script froze it first, and keeps it
    KinObjectState ring;
    XrrHostClock   driver_clock;          // host: a peer driver's stamps onto the host clock
    Fvector        applied_vel{ 0.f, 0.f, 0.f };
    u8             wire_flags{ 0 };       // state bits of the newest stamp seen
    u32            wire_flags_ms{ 0 };
    bool           has_wire_flags{ false };
    u8             applied_flags{ 0 };    // engine/lights as this copy shows them
    u8             wire_rpm{ 0 };         // share of m_max_rpm, of 255
    u8             wire_gear{ 0 };
    u8             applied_gear{ 0 };     // the last gear this copy clicked into
    s8             applied_steer{ 0 };    // as the seated avatar plays it
    s8             wheel_steer{ 0 };      // as the copy's steer joints are set
    bool           wheels_turning{ false };
    xr_vector<PartRef> parts;             // by store order

    // Authority: this machine simulates the car and streams it.
    bool        has_sent{ false };
    u8          sent_flags{ 0 };
    u8          sent_rpm{ 0 };
    u8          sent_gear{ 0 };
    u32         last_sent_ms{ 0 };
    Fvector     last_sent_pos{ 0.f, 0.f, 0.f };
    Fquaternion last_sent_q{ 0.f, 0.f, 0.f, 1.f };
    XrrMotionGate motion;
    u8          final_emits{ FINAL_EMITS };

    // Damage. Host: a level reached since the last send. Peer: healths that came before the car.
    bool             damage_dirty{ false };
    bool             has_damage{ false };
    float            damage_health{ 1.f };
    xr_vector<float> damage_wheels;
    xr_vector<float> damage_doors;
};

// Not declared: the level step keeps the spawned rows and releases the cars it pinned.
static xr_hash_map<u16, VehicleNet> s_cars;
static XrrWriter     s_state_writer;
static XrrWriter     s_damage_writer;
static xr_vector<u8> s_relay;

static void forget_wanted(u64 netid, u16 car_id, u8 seat)
{
    xr_hash_map<u64, SeatRef>& wanted = s_level->wanted;
    auto it = wanted.find(netid);
    if (it != wanted.end() && it->second.car == car_id && it->second.seat == seat) wanted.erase(it);
}

static void forget_seat(u16 car_id, u8 seat)
{
    xr_hash_map<u64, SeatRef>& wanted = s_level->wanted;
    for (auto it = wanted.begin(); it != wanted.end();)
    {
        if (it->second.car == car_id && it->second.seat == seat) it = wanted.erase(it);
        else                                                     ++it;
    }
}

static void forget_car(u16 car_id)
{
    xr_hash_map<u64, SeatRef>& wanted = s_level->wanted;
    for (auto it = wanted.begin(); it != wanted.end();)
    {
        if (it->second.car == car_id) it = wanted.erase(it);
        else                          ++it;
    }
}

// Any seat.
static CCar* held_car(CActor* actor)
{
    CHolderCustom* holder = actor->Holder();
    return holder ? holder->cast_car() : nullptr;
}

static CCar* driven_car(CActor* actor)
{
    CCar* car = held_car(actor);
    return car && car->SeatOf(actor) == 0 ? car : nullptr;
}

static bool local_drives(CCar* car)
{
    CActor* actor = Actor();
    return actor && driven_car(actor) == car;
}

static CActor* avatar_of(XrrNetManager& net, u64 netid)
{
    const u16 id = net.dummies().avatar_id(netid);
    return id != u16(-1) ? smart_cast<CActor*>(Level().Objects.net_Find(id)) : nullptr;
}

static void unseat(CActor* avatar)
{
    if (CXrrPeerAvatar* av = smart_cast<CXrrPeerAvatar*>(avatar))
        av->leave_seat();
}

static u64 netid_of(XrrNetManager& net, CActor* actor)
{
    return actor == Actor() ? net.get_my_snetid() : net.dummies().peer_netid(actor->ID());
}

static VehicleNet* spawned_net(u16 id)
{
    auto it = s_cars.find(id);
    return it != s_cars.end() && it->second.spawned ? &it->second : nullptr;
}

// Motion: shell

static CPhysicsShell* active_shell(CCar* car)
{
    CPhysicsShell* shell = car->PPhysicsShell();
    return shell && shell->isActive() ? shell : nullptr;
}

// Above any car's top speed: a faster segment is a teleport or a squeezed stamp pair.
static void clamp_speed(Fvector& vel)
{
    const float sq = vel.square_magnitude();
    if (sq > MAX_SPEED * MAX_SPEED) vel.mul(MAX_SPEED / _sqrt(sq));
}

// set_LinearVel/set_AngularVel refuse a fixed element; the transform geom is the one bound
// to the body. A closed door's element is inactive: its body and geoms are destroyed.
static dBodyID body_of(CPhysicsElement* el)
{
    if (!el || !el->isActive() || !el->has_geoms()) return nullptr;
    return dGeomGetBody(el->geometry(0)->geometry_transform());
}

// Zeroing the spin drops what a wheel joint's reaction gave the car body since the last frame.
static void set_fixed_shell_vel(CPhysicsShell* shell, const Fvector& vel)
{
    const u16 count = shell->get_ElementsNumber();
    for (u16 i = 0; i < count; ++i)
    {
        CPhysicsElement* el = shell->get_ElementByStoreOrder(i);
        if (dBodyID body = body_of(el))
        {
            dBodySetLinearVel(body, vel.x, vel.y, vel.z);
            if (el->isFixed()) dBodySetAngularVel(body, 0.f, 0.f, 0.f);
        }
    }
}

static CPhysicsElement* fixed_wheel(CPhysicsJoint* joint)
{
    CPhysicsElement* el = joint ? joint->PSecond_element() : nullptr;
    return el && el->isFixed() && body_of(el) ? el : nullptr;
}

static bool is_wheel(CCar* car, const CPhysicsElement* el)
{
    for (const auto& kv : car->xrr_wheels())
        if (kv.second.joint && kv.second.joint->PSecond_element() == el) return true;
    return false;
}

static void take_parts(CCar* car, CPhysicsShell* shell, VehicleNet& net_state)
{
    const u16 count = shell->get_ElementsNumber();
    CPhysicsElement* root = count ? shell->get_ElementByStoreOrder(0) : nullptr;
    if (!body_of(root))
    {
        net_state.parts.clear();
        return;
    }
    net_state.parts.resize(count);
    Fmatrix root_xf, root_inv;
    root->GetGlobalTransformDynamic(&root_xf);
    root_inv.invert(root_xf);
    for (u16 i = 0; i < count; ++i)
    {
        CPhysicsElement* el = shell->get_ElementByStoreOrder(i);
        PartRef& part = net_state.parts[i];
        part.el    = el;
        part.body  = body_of(el);
        part.wheel = part.body && is_wheel(car, el);
        if (!part.body) continue;
        Fmatrix bone;
        el->GetGlobalTransformDynamic(&bone);
        part.in_root.mul_43(root_inv, bone);
    }
}

// A frozen part's joints work on a body with no gravity or ground, so they do not keep it where the
// driver's car has it: put each one back where freeze found it. A wheel keeps its own steer and
// spin; turn_wheels sets those.
static void hold_parts(CCar* car, CPhysicsShell* shell, VehicleNet& net_state)
{
    const u16 count = shell->get_ElementsNumber();
    // A split dropped elements since freeze: what is left rests as it stands now.
    if (count != net_state.parts.size()) take_parts(car, shell, net_state);
    if (count < 2 || net_state.parts.size() != count) return;
    CPhysicsElement* root_el = shell->get_ElementByStoreOrder(0);
    if (root_el != net_state.parts[0].el || !body_of(root_el)) return;

    Fmatrix root;
    root_el->GetGlobalTransformDynamic(&root);
    for (u16 i = 1; i < count; ++i)
    {
        CPhysicsElement* el = shell->get_ElementByStoreOrder(i);
        const PartRef& part = net_state.parts[i];
        // A door closed or reopened since freeze has lost or replaced its body.
        if (part.el != el || !part.body || body_of(el) != part.body || !el->isFixed()) continue;
        Fmatrix cur, want, form;
        el->GetGlobalTransformDynamic(&cur);
        want.mul_43(root, part.in_root);
        if (part.wheel)
            form.translate(Fvector().sub(want.c, cur.c));
        else
        {
            Fmatrix inv;
            inv.invert(cur);
            form.mul_43(want, inv);
        }
        el->TransformPosition(form, mh_clear);
    }
}

// TransformPosition turns about the world origin; this turns el about its own.
static void rotate_part(CPhysicsElement* el, const Fvector& axis, float angle)
{
    Fmatrix bone, form;
    el->GetGlobalTransformDynamic(&bone);
    form.rotation(axis, angle);
    Fvector turned;
    form.transform_dir(turned, bone.c);
    form.c.sub(bone.c, turned);
    el->TransformPosition(form, mh_clear);
}

// Where vanilla's steer motor would come to rest: SteerLeft/Right open one limit, SteerIdle centres.
static float steer_target(const CCar::SWheelSteer& steer_wheel, CCar::eStateSteer state)
{
    if (state == CCar::idle) return 0.f;
    return (state == CCar::left) == (steer_wheel.pos_right < 0.f) ? steer_wheel.hi_limit : steer_wheel.lo_limit;
}

// A copy's wheels touch no ground to roll on, so the replay turns their poses. Steer before
// roll: one integrated steer+roll rate tilts the axle off the steer axis for good.
static bool turn_wheels(CCar* car, const Fvector& up, const Fvector& vel)
{
    const float dt = Device.fTimeDelta;
    // Nothing turned: a pending steer must not let a parked copy fall asleep.
    if (dt <= EPS) return true;
    bool turning = false;

    const float max_step = car->xrr_steering_speed() * dt;
    for (const CCar::SWheelSteer& steer_wheel : car->xrr_steering_wheels())
    {
        CPhysicsJoint* joint = steer_wheel.pwheel->joint;
        CPhysicsElement* el = max_step > EPS ? fixed_wheel(joint) : nullptr;
        if (!el) continue;
        const float err = steer_target(steer_wheel, car->e_state_steer) - joint->GetAxisAngle(0);
        if (_abs(err) < STEER_EPS) continue;
        // The hinge2 steer angle grows as the wheel turns the other way from the car body.
        Fvector axis;
        joint->GetAxisDirDynamic(0, axis);
        rotate_part(el, axis, -clampr(err, -max_step, max_step));
        turning = true;
    }

    // Rolling without slip, projected on the axle: w = (up x v) / r.
    Fvector roll;
    roll.crossproduct(up, vel);
    for (const auto& kv : car->xrr_wheels())
    {
        const CCar::SWheel& wheel = kv.second;
        CPhysicsElement* el = wheel.radius > EPS_L ? fixed_wheel(wheel.joint) : nullptr;
        if (!el) continue;
        Fvector axle;
        wheel.joint->GetAxisDirDynamic(1, axle);
        const float rate = axle.dotproduct(roll) / wheel.radius;
        if (fis_zero(rate)) continue;
        rotate_part(el, axle, rate * dt);
        turning = true;
    }
    return turning;
}

static u8 rpm_byte(const CCar* car)
{
    return u8(iFloor(clampr(car->xrr_rpm_share(), 0.f, 1.f) * 255.f + 0.5f));
}

// The scripted freeze, no gravity, through level geometry, so only the replayed transform moves
// it, but each body keeps its own mass: Fix()'s 1e8 kg times the written speed is what a
// character's collision damage and every contact read. play_back keeps the bodies enabled while
// someone sits.
static void freeze(CCar* car, VehicleNet& net_state)
{
    CPhysicsShell* shell = active_shell(car);
    if (!shell) return;
    // A copy's engine is the stream's sound; b_engine_on would also drive its wheels.
    const bool engine_on = car->b_engine_on;
    const u8   rpm       = rpm_byte(car);
    const u8   gear      = car->xrr_gear();
    car->xrr_engine_to_replay();

    // Store order 0 is the chassis; a closed door's element is inactive and has no body.
    const u16 count = shell->get_ElementsNumber();
    CPhysicsElement* root = count ? shell->get_ElementByStoreOrder(0) : nullptr;
    net_state.we_froze = root && root->isActive() && !root->isFixed();
    if (net_state.we_froze)
    {
        for (u16 i = 0; i < count; ++i)
        {
            CPhysicsElement* el = shell->get_ElementByStoreOrder(i);
            if (!el->isActive()) continue;
            el->Fix();
            if (dBodyID body = body_of(el)) dBodySetMass(body, el->getMassTensor());
        }
        shell->collide_class_bits().set(CB_NC_STATIC, TRUE);
        // The per-frame pose writes strain the joints: a copy would shed parts the driver's car keeps.
        shell->BlockBreaking();
    }
    take_parts(car, shell, net_state);
    net_state.kinematic     = true;
    net_state.applied_vel.set(0.f, 0.f, 0.f);
    net_state.applied_flags = car->xrr_lights_on() ? VF_LIGHTS : 0;
    if (engine_on) net_state.applied_flags |= VF_ENGINE;
    net_state.applied_steer = 0;
    net_state.wheel_steer   = car->e_state_steer == CCar::right ? 1 : car->e_state_steer == CCar::left ? -1 : 0;
    net_state.wheels_turning = false;
    if (!net_state.has_wire_flags)
    {
        net_state.wire_flags = net_state.applied_flags;
        net_state.wire_rpm   = rpm;
        net_state.wire_gear  = gear;
    }
    net_state.applied_gear = net_state.wire_gear;
    // xrr_engine_to_replay zeroed the rpm, and the running sound reads it before the next tick.
    car->xrr_set_gear(net_state.wire_gear);
    car->xrr_set_rpm_share(net_state.wire_rpm / 255.f);
    net_state.driver_clock.reset();
}

static void clear_replay(VehicleNet& net_state)
{
    net_state.kinematic = net_state.we_froze = false;
    net_state.ring = KinObjectState{};
    net_state.driver_clock.reset();
    net_state.applied_vel.set(0.f, 0.f, 0.f);
    net_state.wire_flags     = 0;
    net_state.has_wire_flags = false;
    net_state.applied_flags  = 0;
    net_state.wire_rpm       = 0;
    net_state.wire_gear      = 0;
    net_state.applied_gear   = 0;
    net_state.applied_steer  = 0;
    net_state.parts.clear();
}

// This machine simulates the car from here on; vel carries the replayed motion over. Only the
// host unblocks breaking: a peer's split arrives with the copy's spawn.
static void release(CCar* car, VehicleNet& net_state, const Fvector& vel, bool unblock_breaking)
{
    if (CPhysicsShell* shell = active_shell(car))
    {
        if (net_state.we_froze)
        {
            // Inactive ones too: a door closed while fixed keeps the flag through its reopening.
            const u16 count = shell->get_ElementsNumber();
            for (u16 i = 0; i < count; ++i)
                shell->get_ElementByStoreOrder(i)->ReleaseFixed();
            shell->collide_class_bits().set(CB_NC_STATIC, FALSE);
            if (unblock_breaking) shell->UnblockBreaking();
        }
        shell->Enable();
        shell->set_LinearVel(vel);
    }
    // A gear that differs from the stream's would step through the gearbox, clicking.
    car->xrr_set_gear(net_state.wire_gear);
    // Vanilla leaves an engine running when its driver gets out.
    if ((net_state.applied_flags & VF_ENGINE) && !car->b_engine_on)
    {
        car->xrr_engine_from_replay();
        if (!car->b_engine_on) car->m_car_sound->Stop();
        else                   car->xrr_set_rpm_share(net_state.wire_rpm / 255.f);
    }
    // What the copies were last shown: a different state goes out as an edge.
    net_state.sent_flags  = net_state.applied_flags;
    net_state.has_sent    = false;
    net_state.final_emits = 0;
    clear_replay(net_state);
}

// Host: the avatar left. Resume from the driver's last word, keep its motion, and
// stream the car until it settles.
static void host_take_over(CCar* car, VehicleNet& net_state)
{
    net_state.motion.last_moved_ms = Device.dwTimeGlobal;
    if (!net_state.kinematic) return;

    Fvector vel{ 0.f, 0.f, 0.f };
    const KinObjectState& ring = net_state.ring;
    if (ring.count > 0)
    {
        const KinSnap& last = ring.snaps[ring.count - 1];
        if (CPhysicsShell* shell = active_shell(car))
        {
            Fmatrix xf;
            xf.mk_xform(last.quat, last.pos);
            shell->SetGlTransformDynamic(xf);
            shell->InterpolateGlobalTransform(&car->XFORM());
        }
        if (ring.count > 1)
        {
            const KinSnap& prev = ring.snaps[ring.count - 2];
            const s32 dt = xrr_ms_diff(last.host_ms, prev.host_ms);
            if (dt > 0)
            {
                vel.sub(last.pos, prev.pos);
                vel.div(float(dt) / 1000.f);
                clamp_speed(vel);
            }
        }
    }
    release(car, net_state, vel, true);
}

// A copy at its own mass with nothing under it keeps any push it gets; one that moved is re-posed.
static bool shell_at(CPhysicsShell* shell, const Fvector& pos, const Fquaternion& quat)
{
    Fmatrix cur;
    shell->GetGlobalTransformDynamic(&cur);
    Fquaternion cq;
    cq.set(cur);
    return cur.c.distance_to_sqr(pos) < KIN_NOOP_POS_EPS_SQ
        && _abs(cq.x * quat.x + cq.y * quat.y + cq.z * quat.z + cq.w * quat.w) > KIN_NOOP_QUAT_DOT;
}

static void play_back(CCar* car, VehicleNet& net_state, u32 clock_now, bool clock_valid)
{
    KinObjectState& ring = net_state.ring;
    if (ring.count == 0) return;
    CPhysicsShell* shell = active_shell(car);
    if (!shell) return;

    Fvector pos, vel;
    Fquaternion quat;
    if (clock_valid)
    {
        // A held end is a pose to rest at: an enabled body keeping the rate would drift.
        if (xrr_kin_sample(ring, clock_now, Device.dwTimeDelta, pos, quat, vel))
            vel.set(0.f, 0.f, 0.f);
        clamp_speed(vel);
    }
    else
    {
        const KinSnap& last = ring.snaps[ring.count - 1];
        pos = last.pos;
        quat   = last.quat;
        vel.set(0.f, 0.f, 0.f);
    }

    // Re-applying a resting pose keeps the whole car awake, which only a seated player's glue
    // needs, a passenger's too. The last apply must have zeroed the rate, or the still-awake body drifts.
    if (ring.has_applied && net_state.applied_vel.square_magnitude() == 0.f && !car->HasOccupant() && !net_state.wheels_turning
        && ring.applied_pos.distance_to_sqr(pos) < KIN_NOOP_POS_EPS_SQ
        && _abs(ring.applied_quat.x * quat.x + ring.applied_quat.y * quat.y
              + ring.applied_quat.z * quat.z + ring.applied_quat.w * quat.w) > KIN_NOOP_QUAT_DOT
        && shell_at(shell, ring.applied_pos, ring.applied_quat))
        return;

    if (!shell->isEnabled()) shell->Enable();
    Fmatrix xf;
    xf.mk_xform(quat, pos);
    shell->SetGlTransformDynamic(xf);
    hold_parts(car, shell, net_state);
    set_fixed_shell_vel(shell, vel);
    net_state.wheels_turning = turn_wheels(car, xf.j, vel);
    // The car may have run its own visual update earlier this frame.
    shell->InterpolateGlobalTransform(&car->XFORM());
    net_state.applied_vel  = vel;
    ring.applied_pos  = pos;
    ring.applied_quat = quat;
    ring.has_applied  = true;
}

static void apply_flags(CCar* car, VehicleNet& net_state)
{
    const u8 diff = (net_state.wire_flags ^ net_state.applied_flags) & VF_EDGE_BITS;
    if (diff & VF_ENGINE)
    {
        if (net_state.wire_flags & VF_ENGINE) car->m_car_sound->Start();
        else                          car->m_car_sound->Stop();
    }
    if (diff & VF_LIGHTS)
        car->xrr_set_lights((net_state.wire_flags & VF_LIGHTS) != 0);
    net_state.applied_flags = net_state.wire_flags & VF_EDGE_BITS;

    // Every frame: the engine sound's pitch reads it. Transmission() would also flare it.
    car->xrr_set_rpm_share(net_state.wire_rpm / 255.f);
    if (net_state.wire_gear != net_state.applied_gear)
    {
        car->m_car_sound->TransmissionSwitch();
        net_state.applied_gear = net_state.wire_gear;
    }

    const s8 steer = (net_state.wire_flags & VF_STEER_R) ? 1 : (net_state.wire_flags & VF_STEER_L) ? -1 : 0;
    if (steer != net_state.wheel_steer && active_shell(car))
    {
        car->xrr_steer(steer);
        net_state.wheel_steer = steer;
        // A parked copy's play_back skips the wheel pass unless a wheel is still turning.
        net_state.wheels_turning = true;
    }
    if (steer == net_state.applied_steer) return;
    // steer_Vehicle restarts its cycle on every call. A replayed car's driver is never the local actor.
    if (CActor* driver = car->SeatOccupant(0))
    {
        driver->steer_Vehicle(float(steer));
        net_state.applied_steer = steer;
    }
}

// A wreck's CarExplode stops only an engine that b_engine_on says runs.
static void silence(CCar* car, VehicleNet& net_state)
{
    if (!(net_state.applied_flags & VF_ENGINE)) return;
    car->m_car_sound->Stop();
    net_state.applied_flags &= u8(~VF_ENGINE);
}

// Motion: stream

static bool moved(const Fvector& p0, const Fquaternion& q0,
                  const Fvector& p1, const Fquaternion& q1)
{
    if (p0.distance_to_sqr(p1) > POS_DELTA_SQ) return true;
    float dot = q0.x * q1.x + q0.y * q1.y + q0.z * q1.z + q0.w * q1.w;
    if (dot < 0.f) dot = -dot;
    return dot < QUAT_DOT_MIN;
}

static u8 authority_flags(CCar* car, bool occupied)
{
    u8 flags = 0;
    if (car->b_engine_on)     flags |= VF_ENGINE;
    if (car->xrr_lights_on()) flags |= VF_LIGHTS;
    if (occupied)
    {
        if (car->e_state_steer == CCar::left)  flags |= VF_STEER_L;
        if (car->e_state_steer == CCar::right) flags |= VF_STEER_R;
    }
    return flags;
}

static void write_state(XrrWriter& writer, u16 car_id, u32 stamp, u8 flags,
                        const Fvector& pos, const Fquaternion& quat, u8 rpm, u8 gear)
{
    writer.buf.clear();
    writer.w_u16(car_id);
    writer.w_u32(stamp);
    writer.w_u8(flags);
    writer.w_vec3(pos);
    writer.w_quat_q16(quat);
    writer.w_u8(rpm);
    writer.w_u8(gear);
}

// The sender's own clock stamps it; the host maps a peer's stamps on relay.
static void send_state(XrrHost& host, u16 car_id, u8 flags,
                       const Fvector& pos, const Fquaternion& quat, u8 rpm, u8 gear)
{
    XrrWriter& writer = s_state_writer;
    write_state(writer, car_id, Device.dwTimeGlobal, flags, pos, quat, rpm, gear);
    if (flags & VF_EDGE) host.net.send_rpc_all(XrrMsgType::VEHICLE_STATE, writer.buf);
    else                 host.net.send_rpc_all_unreliable(XrrMsgType::VEHICLE_STATE, writer.buf);
}

static void send_state(XrrPeer& peer, u16 car_id, u8 flags,
                       const Fvector& pos, const Fquaternion& quat, u8 rpm, u8 gear)
{
    XrrWriter& writer = s_state_writer;
    write_state(writer, car_id, Device.dwTimeGlobal, flags, pos, quat, rpm, gear);
    if (flags & VF_EDGE) peer.net.send_to_host_reliable(XrrMsgType::VEHICLE_STATE, writer.buf);
    else                 peer.net.send_to_host_unreliable(XrrMsgType::VEHICLE_STATE, writer.buf);
}

// While the gate is active: ~30 Hz past the dead band, an unsettled sample per
// SLOW_PERIOD_MS under it. Then occupied: a settled keep-alive; empty (host only):
// a few final poses, then silent.
template <class Role>
static void stream(Role& role, CCar* car, VehicleNet& net_state, bool occupied, bool housekeep)
{
    const u32 now = Device.dwTimeGlobal;
    const Fmatrix& xf = car->XFORM();
    const Fvector& pos = xf.c;
    Fquaternion quat;
    quat.set(xf);

    if (housekeep)
        net_state.motion.housekeep(now, pos, quat);

    const u8   flags     = authority_flags(car, occupied);
    const u8   rpm       = rpm_byte(car);
    const u8   gear      = car->xrr_gear();
    const bool in_motion = net_state.motion.active(now);
    const bool moving    = net_state.has_sent && moved(net_state.last_sent_pos, net_state.last_sent_q, pos, quat);
    const u32  since     = now - net_state.last_sent_ms;

    bool due = false;
    if (occupied || in_motion)
    {
        // A car revving in place streams at the moving rate.
        const bool engine_changed = gear != net_state.sent_gear || _abs(int(rpm) - int(net_state.sent_rpm)) >= RPM_STEP;
        const u32 period = moving || engine_changed ? SEND_PERIOD_MS
                         : in_motion                ? XrrMotionGate::SLOW_PERIOD_MS
                                                    : KEEPALIVE_MS;
        due = !net_state.has_sent || since >= period;
        if (moving || in_motion) net_state.final_emits = 0;
    }
    else if (net_state.final_emits < FINAL_EMITS && since >= KEEPALIVE_MS)
    {
        due = true;
        ++net_state.final_emits;
    }
    if (!due && flags == net_state.sent_flags) return;

    u8 wire = flags;
    if (!moving && !in_motion)                 wire |= VF_SETTLED;
    if ((flags ^ net_state.sent_flags) & VF_EDGE_BITS) wire |= VF_EDGE;
    send_state(role, car->ID(), wire, pos, quat, rpm, gear);

    net_state.has_sent      = true;
    net_state.sent_flags    = flags;
    net_state.sent_rpm      = rpm;
    net_state.sent_gear     = gear;
    net_state.last_sent_ms  = now;
    net_state.last_sent_pos = pos;
    net_state.last_sent_q   = quat;
}

// Motion: receive

static void take_state(VehicleNet& net_state, u32 stamp, u8 flags, const Fvector& pos, Fquaternion quat,
                       u8 rpm, u8 gear)
{
    quat.normalize();
    net_state.heard_ms = Device.dwTimeGlobal;
    xrr_kin_push(net_state.ring, stamp, (flags & VF_SETTLED) != 0, pos, quat);
    // The stream and its reliable edges are not ordered against each other.
    if (net_state.has_wire_flags && xrr_ms_diff(stamp, net_state.wire_flags_ms) <= 0) return;
    // A first word (a join snapshot, a new driver) changes no gear this copy heard.
    if (!net_state.has_wire_flags) net_state.applied_gear = gear;
    net_state.wire_flags     = flags & VF_STATE_BITS;
    net_state.wire_flags_ms  = stamp;
    net_state.wire_rpm       = rpm;
    net_state.wire_gear      = gear;
    net_state.has_wire_flags = true;
}

static void relay_state(XrrHost& host, HSteamNetConnection sender,
                        const xr_vector<u8>& raw, u32 stamp, bool edge)
{
    if (raw.size() < STATE_STAMP_OFFSET + 4) return;
    s_relay.assign(raw.begin(), raw.end());
    for (u32 i = 0; i < 4; ++i)
        s_relay[STATE_STAMP_OFFSET + i] = u8(stamp >> (8 * i));
    if (edge) host.net.relay_raw_reliable_except(sender, s_relay);
    else      host.net.relay_player_state_to_all_except(sender, s_relay);
}

static void host_on_state(XrrHost& host, HSteamNetConnection sender, u64 netid, const xr_vector<u8>& raw,
                          CCar* car, u16 car_id, u32 stamp, u8 flags, const Fvector& pos,
                          const Fquaternion& quat, u8 rpm, u8 gear)
{
    // Only the player in the driver seat drives it: a lost entry race's stream ends here.
    CActor* avatar = avatar_of(host.net, netid);
    VehicleNet* net_state = car ? spawned_net(car_id) : nullptr;
    if (!net_state || !avatar || driven_car(avatar) != car) return;

    net_state->driver_clock.observe(stamp);
    const u32 now = Device.dwTimeGlobal;
    stamp += now - net_state->driver_clock.host_now(now);
    relay_state(host, sender, raw, stamp, (flags & VF_EDGE) != 0);
    take_state(*net_state, stamp, flags, pos, quat, rpm, gear);
}

static void peer_on_state(u16 car_id, u32 stamp, u8 flags, const Fvector& pos, const Fquaternion& quat,
                          u8 rpm, u8 gear)
{
    xrr_host_clock().observe(stamp);
    // Only an edge (the join snapshot) opens an entry for a car not spawned here: a late
    // pose would revive a destroyed car's, and the id's next car would take it.
    auto it = s_cars.find(car_id);
    if (it == s_cars.end())
    {
        if (!(flags & VF_EDGE)) return;
        it = s_cars.emplace(car_id, VehicleNet{}).first;
    }
    take_state(it->second, stamp, flags, pos, quat, rpm, gear);
}

struct StateMsg
{
    u16         car_id;
    u32         stamp;
    u8          flags;
    Fvector     pos;
    Fquaternion quat;
    u8          rpm;
    u8          gear;
    CCar*       car;
};

// False when the message is dropped before either side's own work.
static bool read_state_msg(XrrReader& rd, StateMsg& msg)
{
    msg.car_id = rd.r_u16();
    msg.stamp  = rd.r_u32();
    msg.flags  = rd.r_u8();
    msg.pos    = rd.r_vec3();
    msg.quat      = rd.r_quat_q16();
    msg.rpm    = rd.r_u8();
    msg.gear   = rd.r_u8();
    if (!rd.good() || !g_pGameLevel) return false;

    // A pose that sat in the queue through a load is history; an edge must still land.
    if (!(msg.flags & VF_EDGE) && xrr_msg_queue_wait_ms() > STALE_MS) return false;

    msg.car = smart_cast<CCar*>(Level().Objects.net_Find(msg.car_id));
    return !(msg.car && local_drives(msg.car));
}

void xrr_handle_vehicle_state(XrrUp& up)
{
    StateMsg msg;
    if (!read_state_msg(up.rd, msg)) return;
    host_on_state(up.host, up.conn, up.sender, up.raw, msg.car, msg.car_id, msg.stamp, msg.flags, msg.pos, msg.quat,
                  msg.rpm, msg.gear);
}

void xrr_handle_vehicle_state(XrrDown& down)
{
    StateMsg msg;
    if (!read_state_msg(down.rd, msg)) return;
    peer_on_state(msg.car_id, msg.stamp, msg.flags, msg.pos, msg.quat, msg.rpm, msg.gear);
}

// Damage

// Health lives on the host: it sends a car's healths on every damage level reached, and each
// copy applies the levels they reach. conn Invalid: to every peer.
static void host_send_damage(XrrHost& host, HSteamNetConnection conn, CCar* car)
{
    XrrWriter& writer = s_damage_writer;
    writer.buf.clear();
    writer.w_u16(car->ID());
    writer.w_f32(car->GetfHealth());
    writer.w_u8(u8(car->xrr_wheels().size()));
    for (const auto& kv : car->xrr_wheels())
        writer.w_f32(kv.second.GetHealth());
    writer.w_u8(u8(car->xrr_doors().size()));
    for (const auto& kv : car->xrr_doors())
        writer.w_f32(kv.second.GetHealth());

    if (conn == k_HSteamNetConnection_Invalid)
        host.net.send_rpc_world(XrrMsgType::VEHICLE_DAMAGE, writer.buf);
    else
        XrrRpcDispatcher::send_reliable(conn, XrrMsgType::VEHICLE_DAMAGE, writer.buf);
}

static void apply_damage(CCar* car, float health, const xr_vector<float>& wheels, const xr_vector<float>& doors)
{
    // Death is EXPLOSIVE_EXPLODE's; a zero here would also run scripts' destroyed-car paths.
    if (health <= 0.f || !car->g_Alive() || car->CPHDestroyable::Destroyed()) return;
    if (car->xrr_damage_apply(health, wheels, doors) || s_peer_level->damage_mismatch_logged) return;
    s_peer_level->damage_mismatch_logged = true;
    Msg("![xrRazom][vehicle] car %u: host has %u wheels / %u doors, this copy %u / %u; parts left undamaged",
        car->ID(), u32(wheels.size()), u32(doors.size()),
        u32(car->xrr_wheels().size()), u32(car->xrr_doors().size()));
}

static void read_healths(XrrReader& rd, xr_vector<float>& out)
{
    const u8 count = rd.r_u8();
    out.resize(rd.good() ? count : 0);
    for (float& health : out)
        health = rd.r_f32();
}

void xrr_handle_vehicle_damage(XrrReader& rd)
{
    static xr_vector<float> wheels, doors;
    const u16   car_id = rd.r_u16();
    const float health = rd.r_f32();
    read_healths(rd, wheels);
    read_healths(rd, doors);
    if (!rd.good() || !g_pGameLevel) return;

    if (CCar* car = smart_cast<CCar*>(Level().Objects.net_Find(car_id)))
    {
        apply_damage(car, health, wheels, doors);
        return;
    }

    // Kept for the car's spawn, as an edge VEHICLE_STATE is.
    auto it = s_cars.find(car_id);
    if (it == s_cars.end())
        it = s_cars.emplace(car_id, VehicleNet{}).first;
    VehicleNet& net_state = it->second;
    if (net_state.spawned) return;
    net_state.heard_ms      = Device.dwTimeGlobal;
    net_state.has_damage    = true;
    net_state.damage_health = health;
    net_state.damage_wheels = wheels;
    net_state.damage_doors  = doors;
}

static bool housekeep_due()
{
    u32& accum = s_level->housekeep_accum;
    accum += Device.dwTimeDelta;
    const bool housekeep = accum >= HOUSEKEEP_MS;
    if (housekeep) accum %= HOUSEKEEP_MS;
    return housekeep;
}

// Each spawned car that still stands; a wreck is only silenced.
template <class Visit>
static void for_each_live_car(Visit&& visit)
{
    for (auto it = s_cars.begin(); it != s_cars.end();)
    {
        const u16 id = it->first;
        VehicleNet& net_state = it->second;
        if (!net_state.spawned)
        {
            // Its car never came: a later spawn on a recycled id must not take this pose.
            if (Device.dwTimeGlobal - net_state.heard_ms > PENDING_MS) it = s_cars.erase(it);
            else                                              ++it;
            continue;
        }
        ++it;
        CCar* car = smart_cast<CCar*>(Level().Objects.net_Find(id));
        if (!car) continue;
        if (car->CPHDestroyable::Destroyed())
        {
            silence(car, net_state);
            continue;
        }
        visit(car, net_state);
    }
}

static void replay(CCar* car, VehicleNet& net_state, u32 clock_now, bool clock_valid)
{
    if (!net_state.kinematic) freeze(car, net_state);
    if (!net_state.kinematic) return;
    play_back(car, net_state, clock_now, clock_valid);
    apply_flags(car, net_state);
}

// The host replays only the cars an avatar drives.
static void host_motion_tick(XrrHost& host)
{
    CActor* actor = Actor();
    CCar* mine = actor ? driven_car(actor) : nullptr;
    const bool may_send = host.net.has_active_peers() && !host.net.host_broadcast_settling();
    const bool housekeep = housekeep_due();
    const u32  clock_now = Device.dwTimeGlobal;

    for_each_live_car([&](CCar* car, VehicleNet& net_state) {
        // Before the replay branch: a peer driver's crash damages the host's copy.
        if (net_state.damage_dirty)
        {
            // Death goes out as the explode edge; a joiner gets the healths in its join state.
            if (!car->g_Alive() || car->b_exploded || !host.net.has_active_peers())
                net_state.damage_dirty = false;
            else if (may_send)
            {
                host_send_damage(host, k_HSteamNetConnection_Invalid, car);
                net_state.damage_dirty = false;
            }
        }

        if (car != mine && car->Engaged())
        {
            replay(car, net_state, clock_now, true);
            return;
        }

        // A take-over the attach/detach hooks missed (a raw detach, a failed exit retried).
        if (net_state.kinematic) host_take_over(car, net_state);
        if (may_send) stream(host, car, net_state, car == mine, housekeep);
    });
}

// A peer replays every car but the one its actor drives.
static void peer_motion_tick(XrrPeer& peer)
{
    CActor* actor = Actor();
    CCar* mine = actor ? driven_car(actor) : nullptr;
    const bool housekeep   = housekeep_due();
    const bool clock_valid = xrr_host_clock().valid();
    const u32  clock_now   = xrr_host_clock().host_now(Device.dwTimeGlobal);

    for_each_live_car([&](CCar* car, VehicleNet& net_state) {
        if (car != mine)
        {
            replay(car, net_state, clock_now, clock_valid);
            return;
        }

        // A take-over the attach/detach hooks missed (a raw detach, a failed exit retried).
        if (net_state.kinematic)
        {
            const Fvector vel = net_state.applied_vel;
            release(car, net_state, vel, false);
        }
        stream(peer, car, net_state, true, housekeep);
    });
}

// Seat edges

static void write_seat(XrrWriter& writer, u16 car_id, u64 occupant, u8 seat)
{
    writer.w_u16(car_id);
    writer.w_u64(occupant);
    writer.w_u8(seat);
}

// conn Invalid: to every peer.
static void host_seat_send(XrrHost& host, HSteamNetConnection conn, u16 car_id, u64 occupant, u8 seat)
{
    XrrWriter writer;
    write_seat(writer, car_id, occupant, seat);
    if (conn == k_HSteamNetConnection_Invalid)
        host.net.send_rpc_all(XrrMsgType::VEHICLE_SEAT, writer.buf);
    else
        XrrRpcDispatcher::send_reliable(conn, XrrMsgType::VEHICLE_SEAT, writer.buf);
}

static void peer_seat_send(XrrPeer& peer, u16 car_id, u64 occupant, u8 seat)
{
    XrrWriter writer;
    write_seat(writer, car_id, occupant, seat);
    peer.net.send_to_host_reliable(XrrMsgType::VEHICLE_SEAT, writer.buf);
}

// Engine bridge

// avatar_on_*_vehicle: actor_on_*_vehicle for a remote player's body, on every machine.
static void raise_avatar_vehicle(pcstr fn, CActor* avatar, CCar* car, int seat)
{
    ::luabind::functor<void> funct;
    if (ai().script_engine().functor(fn, funct))
        funct(avatar->lua_game_object(), car->lua_game_object(), seat);
}

// A car brought online here may stand elsewhere, or less damaged, on a peer that already
// had it. Its RestoreEffect ran before this, so no level marked it.
static void host_on_car_spawned(XrrHost&, VehicleNet& net_state)
{
    net_state.motion.last_moved_ms = Device.dwTimeGlobal;
    net_state.final_emits   = 0;
    net_state.damage_dirty  = true;
}

static void peer_on_car_spawned(XrrPeer&, CCar* car, VehicleNet& net_state)
{
    freeze(car, net_state);
    if (net_state.has_damage)
    {
        apply_damage(car, net_state.damage_health, net_state.damage_wheels, net_state.damage_doors);
        net_state.has_damage = false;
        net_state.damage_wheels.clear();
        net_state.damage_doors.clear();
    }
}

void xrr_vehicle_on_car_spawned(CCar* car)
{
    VehicleNet& net_state = s_cars[car->ID()];
    // A joiner keeps recent state that named this car before it spawned; anything else
    // belonged to a former holder of the id.
    const bool pending = !net_state.spawned && (net_state.has_wire_flags || net_state.has_damage)
                         && Device.dwTimeGlobal - net_state.heard_ms <= PENDING_MS;
    if (!pending) net_state = VehicleNet{};
    net_state.spawned = true;

    if (XrrHost* host = xrr_host())      host_on_car_spawned(*host, net_state);
    else if (XrrPeer* peer = xrr_peer()) peer_on_car_spawned(*peer, car, net_state);
}

static void host_on_vehicle_attached(XrrHost& host, CActor* actor, CCar* car, int seat)
{
    const bool local = actor == Actor();

    // Authority follows the driver seat alone.
    if (VehicleNet* net_state = seat == 0 ? spawned_net(car->ID()) : nullptr)
    {
        if (local && net_state->kinematic)
        {
            const Fvector vel = net_state->applied_vel;
            release(car, *net_state, vel, true);
        }
        else if (!local)
        {
            // Held where it stands until the driver's stream arrives.
            if (!net_state->kinematic) freeze(car, *net_state);
            // use_HolderEx has just started the steering idle.
            net_state->applied_steer = 0;
        }
    }

    if (!local) raise_avatar_vehicle("_G.xrr_avatar_on_attach_vehicle", actor, car, seat);

    if (const u64 netid = netid_of(host.net, actor))
        host_seat_send(host, k_HSteamNetConnection_Invalid, car->ID(), netid, u8(seat));
}

static void peer_on_vehicle_attached(XrrPeer& peer, CActor* actor, CCar* car, int seat)
{
    const bool local = actor == Actor();

    if (VehicleNet* net_state = seat == 0 ? spawned_net(car->ID()) : nullptr)
    {
        if (local && net_state->kinematic)
        {
            const Fvector vel = net_state->applied_vel;
            release(car, *net_state, vel, false);
        }
        else if (!local)
            net_state->applied_steer = 0;
    }

    // A peer seats remote avatars only on the host's word.
    if (!local)
    {
        raise_avatar_vehicle("_G.xrr_avatar_on_attach_vehicle", actor, car, seat);
        return;
    }
    if (const u64 netid = netid_of(peer.net, actor))
        peer_seat_send(peer, car->ID(), netid, u8(seat));
}

void xrr_on_vehicle_attached(CActor* actor, CHolderCustom* holder, int seat)
{
    if (!g_pGameLevel || !holder) return;
    CCar* car = holder->cast_car();
    if (!car) return;
    if (XrrHost* host = xrr_host())      host_on_vehicle_attached(*host, actor, car, seat);
    else if (XrrPeer* peer = xrr_peer()) peer_on_vehicle_attached(*peer, actor, car, seat);
}

static void host_on_vehicle_detached(XrrHost& host, CActor* actor, CCar* car, int seat)
{
    const u16 car_id = car->ID();
    const bool local = actor == Actor();

    // A death or the car's destroy must not reseat it.
    if (!local)
        forget_wanted(host.net.dummies().peer_netid(actor->ID()), car_id, u8(seat));

    // Absent once the car's own destroy is under way.
    if (VehicleNet* net_state = !local && seat == 0 ? spawned_net(car_id) : nullptr)
        host_take_over(car, *net_state);

    if (!local) raise_avatar_vehicle("_G.xrr_avatar_on_detach_vehicle", actor, car, seat);

    host_seat_send(host, k_HSteamNetConnection_Invalid, car_id, 0, u8(seat));
}

static void peer_on_vehicle_detached(XrrPeer& peer, CActor* actor, CCar* car, int seat)
{
    const u16 car_id = car->ID();
    const bool local = actor == Actor();

    if (!local)
    {
        // A death or the car's destroy must not reseat it.
        forget_wanted(peer.net.dummies().peer_netid(actor->ID()), car_id, u8(seat));
        raise_avatar_vehicle("_G.xrr_avatar_on_detach_vehicle", actor, car, seat);
        return;
    }

    // Absent once the car's own destroy is under way.
    if (VehicleNet* net_state = seat == 0 ? spawned_net(car_id) : nullptr)
    {
        // Ahead of the vacancy on the same reliable channel: the host resumes from this pose.
        // Engine state before freeze, which hands the engine to the replay.
        const u8 flags = authority_flags(car, false);
        const u8 rpm   = rpm_byte(car);
        const u8 gear  = car->xrr_gear();
        freeze(car, *net_state);
        const Fmatrix& xf = car->XFORM();
        Fquaternion quat;
        quat.set(xf);
        send_state(peer, car_id, flags | VF_SETTLED | VF_EDGE, xf.c, quat, rpm, gear);
    }

    peer_seat_send(peer, car_id, 0, u8(seat));
}

void xrr_on_vehicle_detached(CActor* actor, CHolderCustom* holder, int seat)
{
    if (!g_pGameLevel || !holder) return;
    CCar* car = holder->cast_car();
    if (!car) return;
    if (XrrHost* host = xrr_host())      host_on_vehicle_detached(*host, actor, car, seat);
    else if (XrrPeer* peer = xrr_peer()) peer_on_vehicle_detached(*peer, actor, car, seat);
}

void xrr_vehicle_note_saved_seat(u16& car_id, u8& seat)
{
    s_saved_seat = SeatRef{ NO_CAR, 0 };
    XrrNetManager* mgr = XrrNetManager::get();
    CActor* actor = g_pGameLevel ? Actor() : nullptr;
    CCar* car = actor && mgr && mgr->is_session_active() ? held_car(actor) : nullptr;
    const int seat_index = car ? car->SeatOf(actor) : 0;
    if (seat_index > 0) s_saved_seat = SeatRef{ car->ID(), u8(seat_index) };
    car_id = s_saved_seat.car;
    seat   = s_saved_seat.seat;
}

void xrr_vehicle_resume_saved_seat(u16 car_id, u8 seat)
{
    s_saved_seat = SeatRef{ car_id, seat };
}

int xrr_saved_vehicle_seat(CActor* actor, u16 car_id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    // A menu load reattaches before hosting starts.
    if (!mgr || !(mgr->is_session_active() || mgr->will_host()) || actor != Actor() || s_saved_seat.car != car_id)
        return 0;
    if (s_saved_seat.seat)
        Msg("[xrRazom][vehicle] resuming car %u in passenger seat %u", u32(car_id), u32(s_saved_seat.seat));
    return s_saved_seat.seat;
}

// Only a destroy forgets a car: a peer may still be waiting for one that has not spawned.
void xrr_vehicle_on_car_destroyed(u16 id)
{
    forget_car(id);
    s_cars.erase(id);
}

// A spawn's own RestoreEffect finds no spawned entry yet; xrr_vehicle_on_car_spawned marks it.
void xrr_vehicle_on_car_damage(u16 car_id)
{
    if (!xrr_host()) return;
    if (VehicleNet* net_state = spawned_net(car_id))
        net_state->damage_dirty = true;
}

bool xrr_vehicle_is_kinematic(u16 id)
{
    auto it = s_cars.find(id);
    return it != s_cars.end() && it->second.kinematic;
}

bool xrr_vehicle_sender_drives(XrrHost& host, u64 sender, CCar* car)
{
    CActor* avatar = avatar_of(host.net, sender);
    return avatar && driven_car(avatar) == car;
}

// Seats

// The entry can fail (car not spawned yet, or taken); the next tick retries.
static void reconcile(CActor* avatar, u64 netid)
{
    SeatRef want{ NO_CAR, 0 };
    if (avatar->g_Alive())
    {
        auto it = s_level->wanted.find(netid);
        if (it != s_level->wanted.end()) want = it->second;
    }

    if (CCar* held = held_car(avatar))
    {
        if (held->ID() == want.car && held->SeatOf(avatar) == want.seat) return;
        unseat(avatar);
    }
    if (avatar->Holder() || want.car == NO_CAR) return;

    CCar* car = smart_cast<CCar*>(Level().Objects.net_Find(want.car));
    if (car && !car->SeatOccupant(want.seat))
        avatar->use_HolderEx(car, true, want.seat);
}

static bool car_on_this_level(u16 car_id)
{
    const CALifeSimulator* alife = ai().get_alife();
    const CLevelGraph* lg = ai().get_level_graph();
    CSE_ALifeDynamicObject* se = alife ? alife->objects().object(car_id, true) : nullptr;
    return se && lg && smart_cast<CSE_ALifeCar*>(se)
        && ai().game_graph().vertex(se->m_tGraphID)->level_id() == lg->level_id();
}

// The tick then unseats the claimant's avatar if it already sat there.
static void refuse_seat(XrrHost& host, HSteamNetConnection sender, u64 netid, u16 car_id, u8 seat)
{
    forget_wanted(netid, car_id, seat);
    host_seat_send(host, sender, car_id, SEAT_REFUSED, seat);
}

static void host_on_seat(XrrHost& host, HSteamNetConnection sender, u64 netid, u16 car_id, u64 occupant,
                         u8 seat)
{
    if (occupant && occupant != netid) return;
    CActor* avatar = avatar_of(host.net, netid);

    if (occupant)
    {
        CCar* car = smart_cast<CCar*>(Level().Objects.net_Find(car_id));
        // A peer that loads seated claims before the host's copy is online; the seat waits
        // for the car to spawn near the avatar.
        if (!car && car_on_this_level(car_id))
        {
            s_level->wanted[netid] = SeatRef{ car_id, seat };
            return;
        }
        // Gone or being destroyed: the host owns the switch.
        if (!car || car->CPHDestroyable::Destroyed() || seat > car->PassengerSeatCount())
        {
            Msg("![xrRazom][vehicle] peer=%llu claims car %u seat %u, %s on the host", netid, car_id, u32(seat),
                !car ? "absent" : car->CPHDestroyable::Destroyed() ? "destroyed" : "no such seat");
            refuse_seat(host, sender, netid, car_id, seat);
            return;
        }
        CActor* sitter = car->SeatOccupant(seat);
        if (sitter && sitter != avatar)
        {
            const u64 owner_netid = netid_of(host.net, sitter);
            Msg("[xrRazom][vehicle] peer=%llu lost car %u seat %u to %llu", netid, car_id, u32(seat), owner_netid);
            if (owner_netid) host_seat_send(host, sender, car_id, owner_netid, seat);
            else             refuse_seat(host, sender, netid, car_id, seat);
            return;
        }
        s_level->wanted[netid] = SeatRef{ car_id, seat };
    }
    else
        forget_wanted(netid, car_id, seat);

    if (avatar) reconcile(avatar, netid);
}

static void peer_on_seat(XrrNetManager* mgr, u16 car_id, u64 occupant, u8 seat)
{
    CActor* actor = Actor();
    CCar* mine = actor ? held_car(actor) : nullptr;
    const bool holding = mine && mine->ID() == car_id && mine->SeatOf(actor) == seat;

    // Names no holder, so the other seats in that car stand.
    if (occupant == SEAT_REFUSED)
    {
        if (!holding) return;
        s_peer_level->must_leave = SeatRef{ car_id, seat };
        actor->use_HolderEx(nullptr, true);
        return;
    }

    forget_seat(car_id, seat);
    // A vacancy never ejects the local actor: a stale one can trail its own re-entry.
    if (!occupant || occupant == mgr->get_my_snetid()) return;

    // Lost an entry race: the host seated the other player first.
    if (holding)
        actor->use_HolderEx(nullptr, true);

    s_level->wanted[occupant] = SeatRef{ car_id, seat };
}

// Peer: the edge's own eject can fail (detach_Vehicle bails when the capsule does not fit).
// Only a claim on the local actor's own seat ejects it.
static void leave_lost_car()
{
    CActor* actor = Actor();
    CCar* mine = actor ? held_car(actor) : nullptr;
    const int seat = mine ? mine->SeatOf(actor) : -1;
    SeatRef& must_leave = s_peer_level->must_leave;
    if (!mine || mine->ID() != must_leave.car || seat != must_leave.seat) must_leave.car = NO_CAR;
    if (!mine) return;

    bool lost = must_leave.car != NO_CAR;
    for (auto it = s_level->wanted.begin(); !lost && it != s_level->wanted.end(); ++it)
        lost = it->second.car == mine->ID() && it->second.seat == seat;
    if (lost)
        actor->use_HolderEx(nullptr, true);
}

void xrr_handle_vehicle_seat(XrrUp& up)
{
    const u16 car_id   = up.rd.r_u16();
    const u64 occupant = up.rd.r_u64();
    const u8  seat     = up.rd.r_u8();
    if (!up.rd.good() || !g_pGameLevel) return;

    host_on_seat(up.host, up.conn, up.sender, car_id, occupant, seat);
}

void xrr_handle_vehicle_seat(XrrDown& down)
{
    const u16 car_id   = down.rd.r_u16();
    const u64 occupant = down.rd.r_u64();
    const u8  seat     = down.rd.r_u8();
    if (!down.rd.good() || !g_pGameLevel) return;

    peer_on_seat(&down.peer.net, car_id, occupant, seat);
}

static bool seats_idle()
{
    return s_level->wanted.empty() && !s_level->any_seated && s_peer_level->must_leave.car == NO_CAR;
}

static void reconcile_avatars(XrrNetManager& net)
{
    bool any_seated = false;
    for (const auto& kv : net.dummies().netid_to_id())
    {
        CActor* avatar = smart_cast<CActor*>(Level().Objects.net_Find(kv.second));
        if (!avatar) continue;
        reconcile(avatar, kv.first);
        if (avatar->Holder()) any_seated = true;
    }
    s_level->any_seated = any_seated;
}

static void host_seat_tick(XrrHost& host)
{
    if (seats_idle()) return;
    reconcile_avatars(host.net);
}

static void peer_seat_tick(XrrPeer& peer)
{
    if (seats_idle()) return;
    // First, so the winner's avatar can take the seat on this same tick.
    leave_lost_car();
    reconcile_avatars(peer.net);
}

// Seats first: a lost race's eject and the winner's seat decide this tick's authority.
void xrr_vehicle_host_tick(XrrHost& host)
{
    if (!g_pGameLevel) return;
    host_seat_tick(host);
    host_motion_tick(host);
}

void xrr_vehicle_peer_tick(XrrPeer& peer)
{
    if (!g_pGameLevel) return;
    peer_seat_tick(peer);
    peer_motion_tick(peer);
}

// Join

static void send_join_states(XrrHost& host, HSteamNetConnection conn)
{
    for (const auto& kv : s_cars)
    {
        const VehicleNet& net_state = kv.second;
        if (!net_state.spawned) continue;
        CCar* car = smart_cast<CCar*>(Level().Objects.net_Find(kv.first));
        if (!car || car->CPHDestroyable::Destroyed()) continue;

        const Fmatrix& xf = car->XFORM();
        Fquaternion quat;
        quat.set(xf);
        const u8 state = net_state.kinematic ? net_state.wire_flags : authority_flags(car, local_drives(car));
        const u8 rpm   = net_state.kinematic ? net_state.wire_rpm   : rpm_byte(car);
        const u8 gear  = net_state.kinematic ? net_state.wire_gear  : car->xrr_gear();
        write_state(s_state_writer, kv.first, Device.dwTimeGlobal,
                    state | VF_SETTLED | VF_EDGE, xf.c, quat, rpm, gear);
        XrrRpcDispatcher::send_reliable(conn, XrrMsgType::VEHICLE_STATE, s_state_writer.buf);
        // An all.spawn or world-object copy starts undamaged on the joiner; a seeded one repeats no level.
        if (car->g_Alive()) host_send_damage(host, conn, car);
    }
}

static void send_join_seat(XrrHost& host, HSteamNetConnection conn, CActor* actor, u64 netid)
{
    CCar* car = actor ? held_car(actor) : nullptr;
    if (car && netid)
        host_seat_send(host, conn, car->ID(), netid, u8(car->SeatOf(actor)));
}

// Poses first: the joiner's tick seats each avatar once it has spawned there.
void xrr_vehicle_send_join(HSteamNetConnection conn)
{
    XrrHost* host = xrr_host();
    if (!host || !g_pGameLevel) return;

    send_join_states(*host, conn);
    send_join_seat(*host, conn, Actor(), host->net.get_my_snetid());
    for (const auto& kv : host->net.dummies().netid_to_id())
        send_join_seat(*host, conn, smart_cast<CActor*>(Level().Objects.net_Find(kv.second)), kv.first);
}

void xrr_vehicle_on_peer_departed(XrrNetManager* mgr, u64 netid)
{
    s_level->wanted.erase(netid);
    if (!mgr || !g_pGameLevel) return;

    if (CActor* avatar = avatar_of(*mgr, netid))
        unseat(avatar);
}

u16 xrr_vehicle_held_by(XrrNetManager* mgr, u64 netid)
{
    if (!g_pGameLevel) return NO_CAR;
    CActor* actor = netid == mgr->get_my_snetid() ? Actor() : avatar_of(*mgr, netid);
    CCar* car = actor ? held_car(actor) : nullptr;
    return car ? car->ID() : NO_CAR;
}

void xrr_vehicle_end_level()
{
    // A solo game may go on with these cars: none stays pinned or keeps a replayed engine.
    for (auto it = s_cars.begin(); it != s_cars.end();)
    {
        VehicleNet& row = it->second;
        if (!row.spawned)
        {
            it = s_cars.erase(it);
            continue;
        }
        CCar* car = g_pGameLevel ? smart_cast<CCar*>(Level().Objects.net_Find(it->first)) : nullptr;
        if (car && row.kinematic)
            release(car, row, Fvector().set(0.f, 0.f, 0.f), xrr_host() != nullptr);
        row = VehicleNet{};
        row.spawned = true;
        ++it;
    }
}

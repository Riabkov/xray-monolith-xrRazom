#pragma once
#include <steam/steamnetworkingtypes.h>

struct XrrUp;
struct XrrDown;
struct XrrHost;

// Below this, skip the re-apply: re-teleporting a settled prop to the same pose
// every frame slides a rider standing on it.
static constexpr float KIN_NOOP_POS_EPS_SQ = 0.002f * 0.002f;  // 2 mm
static constexpr float KIN_NOOP_QUAT_DOT   = 0.99998f;         // ~0.7 deg

// The sender rule of the kinematic ring, shared by the car stream and the prop
// broadcast. Active = moved more than the peer would apply within SETTLE_MS: a
// trailing window, so a bob's turnaround does not stop and restart the stream.
struct XrrMotionGate
{
    static constexpr u32 SETTLE_MS      = 3000;
    static constexpr u32 SLOW_PERIOD_MS = 100;   // under INTERVAL_SAMPLE_MAX_MS

    u32         last_moved_ms{ 0 };
    Fvector     hk_pos{ 0.f, 0.f, 0.f };
    Fquaternion hk_q{ 0.f, 0.f, 0.f, 1.f };
    bool        has_hk{ false };

    // At 10 Hz, not per frame: slow motion never crosses a per-frame threshold.
    void housekeep(u32 now, const Fvector& pos, const Fquaternion& quat);
    bool active(u32 now) const { return now - last_moved_ms <= SETTLE_MS; }
    // While active, an unsettled sample under the channel's dead band.
    bool slow_due(u32 now, u32 since_sent_ms) const
    {
        return active(now) && since_sent_ms >= SLOW_PERIOD_MS;
    }
};

struct PhysSyncEntry
{
    u32     last_sent_frame;        // host frame counter — drives distance-band skip
    u32     last_sent_ms;
    u32     last_settled_emit_ms;   // Device.dwTimeGlobal — throttles settled keep-alive
    u8      settled_emit_count;     // actual settled-pose writes (post amort-cap) — items retire after N
    XrrMotionGate motion;
    Fvector last_sent_pos;
    float   last_sent_qx, last_sent_qy, last_sent_qz, last_sent_qw;
    u32     grace_expire;

    // Classification cache, valid only while `obj` equals a fresh net_Find of the
    // id: never dereference obj/psh before that check.
    class CObject*             obj { nullptr };
    class CPhysicsShellHolder* psh { nullptr };
    bool                       generic { false };  // is_generic_world_item verdict, cached with obj
};

struct KinSnap
{
    u32         host_ms{ 0 };
    Fvector     pos{ 0.f, 0.f, 0.f };
    Fquaternion quat{ 0.f, 0.f, 0.f, 1.f };
    bool        settled{ false };
};

// Peer-side: the newest broadcasts for one prop, played back on the host clock
// a per-prop delay behind it.
struct KinObjectState
{
    static constexpr u8 RING = 6;
    KinSnap snaps[RING];           // ascending host_ms
    u8      count{ 0 };            // 0 = seeded only: kinematic, nothing to play yet
    float   interval_ms{ 0.f };    // host send interval estimate; 0 = no sample yet
    float   delay_ms{ 0.f };       // slewed toward the interval-derived target

    // Last transform applied, for the KIN_NOOP_* re-apply skip.
    Fvector     applied_pos{ 0.f, 0.f, 0.f };
    Fquaternion applied_quat{ 0.f, 0.f, 0.f, 1.f };
    bool        has_applied{ false };
};

// Drops a duplicate or reordered stamp. A settled snapshot is a keep-alive, never
// a send-interval sample.
void xrr_kin_push(KinObjectState& state, u32 stamp, bool settled,
                  const Fvector& pos, const Fquaternion& quat);

// Needs state.count >= 1. Samples the ring a slewed delay behind clock_now, in the
// stamps' clock. lin_vel is the rate of the segment under the sample, or of the
// one that led into a held end; returns true while holding an end.
bool xrr_kin_sample(KinObjectState& state, u32 clock_now, u32 dt_ms,
                    Fvector& pos, Fquaternion& quat, Fvector& lin_vel);

class XrrPhysBroadcast
{
public:
    XrrPhysBroadcast() = default;

    void on_host_tick(XrrHost& host, u32 dt_ms);
    void on_peer_tick(u32 dt_ms);
    void mark_interesting(u16 object_id);
    void mark_explosion_area(const Fvector& center, float radius);
    void on_object_destroyed(u16 id);
    bool is_body_disabled(u16 id) const { return m_body_disabled.count(id) != 0; }

    // Peer-side. Both record the id as peer-kinematic (is_body_disabled); a seed
    // carries no host stamp, so it plays nothing until a broadcast arrives.
    KinObjectState& seed_kinematic(u16 id, class CPhysicsShell* shell);
    void push_kinematic_snapshot(u16 id, u32 host_ms, bool settled, const Fvector& pos,
                                 const Fquaternion& quat, class CPhysicsShell* shell);

    void reset();

private:
    void apply_kinematic_interp(u32 dt_ms);   // peer-side per-frame playback
    void drain_pending_explosions();   // host-side: one Objects walk per tick for all queued mark_explosion_area() calls

    struct PendingExplosion { Fvector center; float radius_sq; };

    xr_hash_map<u16, PhysSyncEntry>  m_tracked;
    xr_hash_map<u16, Fvector>        m_settled;   // id → position when settled
    xr_hash_map<u16, KinObjectState> m_kin_snapshots;   // peer-side: playback buffer per object
    xr_set<u16>                      m_body_disabled;   // peer-side: peer-kinematic ids
    xr_vector<PendingExplosion>      m_pending_explosions;  // host-side: queued explosion marks, drained once per emit tick
    u32 m_tick{ 0 };               // 60 Hz tick counter (drives distance-band skip)
    u32 m_emit_accum{ 0 };         // gates the broadcast loop at EMIT_PERIOD_MS
    u32 m_housekeep_accum{ 0 };    // drives 10 Hz settle/change detection
    u32 m_scan_accum{ 0 };         // drives the 1 Hz telekinesis-grab poll
    u32 m_cursor{ 0 };             // round-robin index for amortized emit
    u32 m_scan_cursor{ 0 };        // amortized discovery cursor over Level().Objects
};

// Bridge functions (called from engine code)

void xrr_on_phys_impulse(u16 target_id, const Fvector& hit_pos,
                         const Fvector& dir, float impulse, u16 bone_id);
void xrr_mark_phys_explosion(const Fvector& center, float radius);
void xrr_physics_end_level();

// A copy moved by replayed transforms (a host prop on a peer, a car another machine
// drives): its contacts are not a crash, and its damage is the authority's to deal.
bool xrr_is_peer_kinematic_prop(u16 id);

// Runtime handlers (called from dispatch)

void xrr_handle_phys_state_bulk(XrrDown& down);
void xrr_handle_phys_impulse(XrrUp& up);
void xrr_handle_phys_impulse(XrrDown& down);

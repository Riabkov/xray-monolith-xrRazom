#pragma once
#include <steam/steamnetworkingtypes.h>

struct XrrReader;
class  XrrNetManager;
class  CPHMovementControl;

struct PhysSyncEntry
{
    u32     last_sent_frame;        // host frame counter — drives distance-band skip
    u32     last_changed_ms;        // Device.dwTimeGlobal — drives SETTLE_MS
    u32     last_settled_emit_ms;   // Device.dwTimeGlobal — throttles settled keep-alive
    u8      settled_emit_count;     // actual settled-pose writes (post amort-cap) — items retire after N
    Fvector last_sent_pos;
    Fvector last_scan_pos;
    float   last_sent_qx, last_sent_qy, last_sent_qz, last_sent_qw;
    u32     grace_expire;

    // Classification cache, valid only while `obj` equals a fresh net_Find of the
    // id: never dereference obj/psh before that check.
    class CObject*             obj { nullptr };
    class CPhysicsShellHolder* psh { nullptr };
    bool                       generic { false };  // is_generic_world_item verdict, cached with obj
};

// Peer-side: the two latest broadcasts for one prop, lerped at now - INTERP_DELAY_MS.
struct KinObjectState
{
    u32         prev_ms;     // arrival time of the older snapshot
    Fvector     prev_pos;
    Fquaternion prev_quat;
    u32         curr_ms;     // arrival time of the newer snapshot
    Fvector     curr_pos;
    Fquaternion curr_quat;
    bool        has_prev;    // true once two broadcasts have arrived

    // Last transform written via set_State, for the KIN_NOOP_* re-apply skip.
    Fvector     applied_pos;
    Fquaternion applied_quat;
    bool        has_applied;
};

class XrrPhysBroadcast
{
public:
    XrrPhysBroadcast() = default;

    void on_host_tick(u32 dt_ms, XrrNetManager* mgr);
    void on_peer_tick(u32 dt_ms, XrrNetManager* mgr);
    void mark_interesting(u16 object_id);
    void mark_explosion_area(const Fvector& center, float radius);
    void on_object_destroyed(u16 id);
    bool is_body_disabled(u16 id) const { return m_body_disabled.count(id) != 0; }

    // Peer-side. Also records the id as peer-kinematic (is_body_disabled).
    void push_kinematic_snapshot(u16 id, const Fvector& pos, const Fquaternion& quat,
                                 class CPhysicsShell* shell);

    void reset();

private:
    void apply_kinematic_interp();     // peer-side per-frame interpolation
    void drain_pending_explosions();   // host-side: one Objects walk per tick for all queued mark_explosion_area() calls

    struct PendingExplosion { Fvector center; float radius_sq; };

    xr_hash_map<u16, PhysSyncEntry>  m_tracked;
    xr_hash_map<u16, Fvector>        m_settled;   // id → position when settled
    xr_hash_map<u16, KinObjectState> m_kin_snapshots;   // peer-side: last 2 broadcasts per object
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
void xrr_physics_sync_reset();

// Not a logger: the contact callback wakes a sleeping prop or corpse body so
// post-sleep contacts integrate.
void xrr_install_proxy_contact_logger(CPHMovementControl* mc);

// Host-authoritative prop on a peer: local collision damage on it would desync
// fracture state against the host's copy.
bool xrr_is_peer_kinematic_prop(u16 id);

void xrr_send_join_physics_objects(HSteamNetConnection conn, u64 netid);

// Runtime handlers (called from dispatch)

void xrr_handle_phys_state_bulk(XrrReader& rd);
void xrr_handle_phys_impulse(XrrReader& rd, HSteamNetConnection sender);
void xrr_handle_join_phys_objects(XrrReader& rd);

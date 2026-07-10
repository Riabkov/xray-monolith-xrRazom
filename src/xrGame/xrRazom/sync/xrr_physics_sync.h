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

    // Classification cache (audit plan 4D): the immutable is_physics_prop cast
    // chain is re-run only when the fresh net_Find pointer differs from `obj`
    // (id recycled). NEVER dereference obj/psh without that pointer-equality
    // check passing first; the dynamic part (shell present + active + sync
    // item) is still verified every tick.
    class CObject*             obj { nullptr };
    class CPhysicsShellHolder* psh { nullptr };
};

// Peer-side per-object snapshot state for kinematic interpolation.  We hold
// the two most recent broadcasts (prev/curr) plus their arrival timestamps,
// and lerp between them at render time = now - INTERP_DELAY_MS so peer renders
// ~100 ms behind real-time but smoothly.  Mirrors the snapshot-interpolation
// pattern from Quake/Source.
struct KinObjectState
{
    u32         prev_ms;     // arrival time of the older snapshot
    Fvector     prev_pos;
    Fquaternion prev_quat;
    u32         curr_ms;     // arrival time of the newer snapshot
    Fvector     curr_pos;
    Fquaternion curr_quat;
    bool        has_prev;    // true once two broadcasts have arrived

    // Last transform actually written via sync->set_State.  apply_kinematic_interp
    // compares the freshly interpolated transform against this and skips the
    // per-frame set_State/XFORM churn when it's within epsilon (Option C — kills
    // the no-op teleport that slides a rider standing on a settled prop).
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

    // Peer-side snapshot buffering for kinematic interpolation.  The bulk
    // handler pushes incoming broadcasts here; apply_kinematic_interp
    // (called from on_peer_tick every frame) reads two snapshots and lerps
    // between them at render time.  Also disables the shell once per object
    // so the local ODE doesn't drive prop motion.
    void push_kinematic_snapshot(u16 id, const Fvector& pos, const Fquaternion& quat,
                                 class CPhysicsShell* shell);

    void reset();

private:
    void apply_kinematic_interp();   // peer-side per-frame interpolation

    xr_hash_map<u16, PhysSyncEntry>  m_tracked;
    xr_hash_map<u16, Fvector>        m_settled;   // id → position when settled
    xr_hash_map<u16, KinObjectState> m_kin_snapshots;   // peer-side: last 2 broadcasts per object
    xr_set<u16>                      m_body_disabled;   // peer-side: shells we've Disabled (one-shot)
    u32 m_tick{ 0 };               // 60 Hz tick counter (drives distance-band skip)
    u32 m_emit_accum{ 0 };         // gates the broadcast loop at EMIT_PERIOD_MS
    u32 m_housekeep_accum{ 0 };    // drives 10 Hz settle/change detection
    u32 m_scan_accum{ 0 };         // drives the 1 Hz telekinesis-grab poll
    u32 m_cursor{ 0 };             // round-robin index for amortized emit
    u32 m_scan_cursor{ 0 };        // amortized discovery cursor over Level().Objects
};

// ── Bridge functions (called from engine code) ─────────────────────────────

void xrr_on_phys_impulse(u16 target_id, const Fvector& hit_pos,
                         const Fvector& dir, float impulse, u16 bone_id);
void xrr_mark_phys_explosion(const Fvector& center, float radius);
void xrr_physics_sync_reset();

// Install a proxy-side contact callback that wakes the prop's ODE body so
// post-sleep contacts integrate.  Momentum transfer itself is left to the
// ODE solver (the avatar's native NET_A/CrPr pipeline supplies real
// control_force-driven velocity — see CXrrPeerAvatar::apply_player_state).
void xrr_install_proxy_contact_logger(CPHMovementControl* mc);

// Predicate: is this prop's body managed as a peer-side kinematic mirror
// (i.e. host-authoritative, replicated via PHYS_STATE_BULK and recorded
// in m_body_disabled)?  Used by CPHCollisionDamageReceiver to suppress
// local collision damage on mirror boxes — host is the only authority
// for fracture / destruction on these props, so any local collision
// damage would just desync (peer's box destroyed while host's intact).
bool xrr_is_peer_kinematic_prop(u16 id);

// ── Join-time bulk ─────────────────────────────────────────────────────────

void xrr_send_join_physics_objects(HSteamNetConnection conn, u64 netid);

// ── Runtime handlers (called from dispatch) ────────────────────────────────

void xrr_handle_phys_state_bulk(XrrReader& rd);
void xrr_handle_phys_impulse(XrrReader& rd, HSteamNetConnection sender);
void xrr_handle_join_phys_objects(XrrReader& rd);

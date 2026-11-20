#pragma once
#include "xrCore/xrCore.h"
#include <unordered_map>
#include <unordered_set>

struct XrrUp;
struct XrrDown;
class  XrrNetManager;
struct XrrHost;
struct XrrPeer;

// Corpse pose sync: host streams a dead NPC's per-element ragdoll pose while
// it is awake (ODE body enabled) and stops once it settles, so an undisturbed
// corpse costs no bandwidth; peers buffer the stream on the host's clock and
// play it, interpolated, onto a disabled (kinematic) mirror shell. Not routed
// through PHYS_STATE_BULK: that channel excludes CEntity and assumes a single
// PHGetSyncItem(0).

struct CorpseElemPose
{
    Fvector     pos{ 0.f, 0.f, 0.f };
    Fquaternion quat{ 0.f, 0.f, 0.f, 1.f };
};

struct CorpseEntry
{
    bool        awake_prev{ false };   // ragdoll was enabled last poll
    bool        settled_sent{ false }; // final settled frame already emitted
    u32         last_emit_ms{ 0 };
    xr_vector<CorpseElemPose> last_sent;
};

struct CorpseSnap
{
    u32  host_ms{ 0 };
    bool settled{ false };
    xr_vector<CorpseElemPose> elems;
};

// Peer: the newest few snapshots, enough to span the playback delay.
struct CorpseStream
{
    static constexpr u8 RING = 5;
    CorpseSnap snaps[RING];        // ascending host_ms
    u8   count{ 0 };
    u32  last_arrival_ms{ 0 };
    bool holding{ false };         // a held pose is applied once, not every frame
    u32  hold_ms{ 0 };
};

class XrrCorpseBroadcast
{
public:
    XrrCorpseBroadcast() = default;

    // Host: safe before the ragdoll shell is active; on_host_tick re-validates.
    void register_corpse(u16 host_id);
    void on_object_removed(u16 host_id);

    void on_host_tick(XrrHost& host, u32 dt_ms);

    void push_pose(u16 id, u32 host_ms, bool settled, u16 ne,
                   const Fvector* pos, const Fquaternion* quat);
    void on_peer_tick(XrrPeer& peer);

    // Peer: the corpse being drag-relayed (0 = none), so the next use-press
    // relays a release; the peer has no local PHCapture to toggle.
    void set_peer_drag(u16 id) { m_peer_drag_id = id; }
    void clear_peer_drag()     { m_peer_drag_id = 0; }
    u16  peer_drag_id() const  { return m_peer_drag_id; }

    void reset();

private:
    std::unordered_map<u16, CorpseEntry> m_corpses;
    u32 m_emit_accum{ 0 };
    u32 m_scan_cursor{ 0 };
    u16 m_peer_drag_id{ 0 };
    u32 m_first_tick_ms{ 0 };   // MISSED logs only 60 s past this
    // Distance-culled ids: their scan re-add is expected, not a MISSED.
    std::unordered_set<u16> m_culled;

    std::unordered_map<u16, CorpseStream> m_streams;

    void scan_for_corpses(XrrNetManager* mgr);
};

// Runtime handlers (called from dispatch)
void xrr_handle_corpse_pose(XrrDown& down);
void xrr_handle_corpse_drag(XrrUp& up);

// Reset (level transition / session end)
void xrr_corpse_end_level();

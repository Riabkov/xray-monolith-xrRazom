#pragma once
#include "xrCore/xrCore.h"
#include <unordered_map>
#include <unordered_set>

struct XrrReader;
class  XrrNetManager;

// Corpse pose sync: host streams a dead NPC's per-element ragdoll pose while
// it is awake (ODE body enabled) and stops once it settles, so an undisturbed
// corpse costs no bandwidth; peers play the stream onto a disabled (kinematic)
// mirror shell. Not routed through PHYS_STATE_BULK: that channel excludes
// CEntity and assumes a single PHGetSyncItem(0).

struct CorpseEntry
{
    bool        awake_prev{ false };   // ragdoll was enabled last poll
    bool        settled_sent{ false }; // final settled frame already emitted
    u32         last_emit_ms{ 0 };
    Fvector     last_root_pos{ 0.f, 0.f, 0.f };
    Fquaternion last_root_quat{ 0.f, 0.f, 0.f, 1.f };
};

class XrrCorpseBroadcast
{
public:
    XrrCorpseBroadcast() = default;

    // Host: safe before the ragdoll shell is active; on_host_tick re-validates.
    void register_corpse(u16 host_id);
    void on_object_removed(u16 host_id);

    void on_host_tick(u32 dt_ms, XrrNetManager* mgr);

    bool is_tracked(u16 host_id) const { return m_corpses.count(host_id) != 0; }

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

    void scan_for_corpses(XrrNetManager* mgr);
};

// Runtime handlers (called from dispatch)
void xrr_handle_corpse_pose(XrrReader& rd);
void xrr_handle_corpse_drag(XrrReader& rd);

// Reset (level transition / session end)
void xrr_corpse_sync_reset();

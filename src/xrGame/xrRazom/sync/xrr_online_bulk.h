#pragma once
#include "../core/xrr_buf.h"
#include "../mirror/xrr_mirror_registry.h"

class XrrNetManager;

// Body yaw in rotateY convention, not getHPB's negated heading.
float xrr_spawn_body_yaw(class CObject* o);

// planner_state doubles as an entity-kind marker. 255 is u8(-1), which the spawn
// apply reads as "no planner override"; 254 says the record is a player avatar.
constexpr u8 XRR_PLANNER_PLAYER_DUMMY = 254;
constexpr u8 XRR_PLANNER_NPC          = 255;

// pose_observable: false at the net_Spawn seam, before the movement manager has run.
void xrr_fill_creature_record(struct PendingMirrorSpawn& e, class CCustomMonster* mon,
                              bool pose_observable);

class OnlineBulkAccumulator
{
public:
    explicit OnlineBulkAccumulator(XrrNetManager& mgr) : m_mgr(mgr) {}

    // Send-side
    void begin(u64 target_netid);
    void add_entity(const PendingMirrorSpawn& e);
    void flush();

    // Recv-side
    void set_inbound_source_netid(u64 n) { m_inbound_source = n; }
    u64  inbound_source_netid() const    { return m_inbound_source; }

    // Session teardown
    void reset();

private:
    static constexpr u16 CHUNK_ENTITIES = 30;

    XrrNetManager& m_mgr;
    XrrWriter      m_writer;
    u16            m_count{ 0 };
    u64            m_target_netid{ 0 };
    u64            m_inbound_source{ 0 };
};

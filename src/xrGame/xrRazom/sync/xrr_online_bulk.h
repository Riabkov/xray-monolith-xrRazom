#pragma once
#include "../core/xrr_buf.h"

class XrrNetManager;

// Body yaw of a live object in rotateY convention (same as the AI bulk's AI_YAW).
// getHPB heading is the negated rotateY angle for every class we mirror — stalker
// XFORM is rotateY(m_body.current.yaw), monsters and actor likewise. Used by every
// ALIFE_ENTITY_ONLINE / ALIFE_ONLINE_BULK writer so mirrors spawn facing the host's heading.
float xrr_spawn_body_yaw(class CObject* o);

// ALIFE_ONLINE_BULK accumulator. Send-side: begin(target_netid), add_entity(...) per
// online entity, flush() for the final chunk — mid-flushes fire automatically at
// CHUNK_ENTITIES to keep each packet under a safe size. Recv-side: stores the host's
// snetid from the bulk header so drain_pending_mirror_spawns can key dummy registration.
class OnlineBulkAccumulator
{
public:
    explicit OnlineBulkAccumulator(XrrNetManager& mgr) : m_mgr(mgr) {}

    // Send-side
    void begin(u64 target_netid);
    void add_entity(u32 host_id, pcstr section,
                    float x, float y, float z, float yaw, u16 gvid, u32 lvid, u8 alive,
                    pcstr weapon_section, u8 active_slot,
                    pcstr visual_name, pcstr character_name,
                    u8 body_state, u8 mental_state, u8 movement_type,
                    u8 flags, u8 planner_state, u8 invulnerable = 0,
                    u64 owner_netid = 0, pcstr community = "");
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

#pragma once
#include "../core/xrr_buf.h"
#include "../mirror/xrr_mirror_registry.h"

class XrrNetManager;

// Body yaw in rotateY convention, not getHPB's negated heading.
float xrr_spawn_body_yaw(class CObject* obj);

// planner_state doubles as an entity-kind marker. 255 is u8(-1), which the spawn
// apply reads as "no planner override"; 254 says the record is a player avatar.
constexpr u8 XRR_PLANNER_PLAYER_DUMMY = 254;
constexpr u8 XRR_PLANNER_NPC          = 255;

// pose_observable: false at the net_Spawn seam, before the movement manager has run.
void xrr_fill_creature_record(struct PendingMirrorSpawn& entry, class CCustomMonster* mon,
                              bool pose_observable);

class CSE_Abstract;
class CSE_ALifeDynamicObject;

// A creature the host mirrors on peers, by rows or by record: every parentless
// creature but actors (avatars among them) and a-life phantoms. The peer's class
// rule for objects, in xrr_is_npc_mirror, must stay equal to this.
bool xrr_creature_is_mirrored(const CSE_Abstract* se);

// Host: a mirrored creature that comes online from its rows, not a record. Crows
// and psy-dog phantoms keep the record.
bool xrr_creature_rides_rows(const CSE_Abstract* se);

// Host: one XRR_ONLINE_ROWS entry. live: the creature's client object, for the
// tail's live state and its children's refresh; null at the a-life online edge.
void xrr_write_creature_online_entry(XrrWriter& writer, CSE_ALifeDynamicObject* root,
                                     class CCustomMonster* live);

// The largest entry a row message carries: under GNS's 512 KB reliable cap, with
// room for the bulk head. A send over the cap closes the peer's connection.
constexpr u32 XRR_ONLINE_ENTRY_MAX_BYTES = 480 * 1024;

class OnlineBulkAccumulator
{
public:
    explicit OnlineBulkAccumulator(XrrNetManager& mgr) : m_mgr(mgr) {}

    // Send-side
    void begin(u64 target_netid);
    void add_entity(const PendingMirrorSpawn& entry);
    // Returns the entry's bytes.
    u32  add_creature_rows(CSE_ALifeDynamicObject* root, class CCustomMonster* live);
    // One whole entry, kind byte included.
    void add_entry(const XrrWriter& entry);
    void flush();

    // Recv-side
    void set_inbound_source_netid(u64 netid) { m_inbound_source = netid; }
    u64  inbound_source_netid() const    { return m_inbound_source; }

    // Session teardown
    void reset();

private:
    void flush_if_full();
    void send_chunk(pcstr what);

    static constexpr u16 CHUNK_ENTITIES = 30;
    // A creature with its inventory is 5-30 KB; GNS caps a message at 512 KB.
    static constexpr u32 CHUNK_BYTES    = 128 * 1024;

    XrrNetManager& m_mgr;
    XrrWriter      m_writer;
    u16            m_count{ 0 };
    u64            m_target_netid{ 0 };
    u64            m_inbound_source{ 0 };
};

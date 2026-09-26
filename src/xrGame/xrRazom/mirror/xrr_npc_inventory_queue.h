#pragma once
#include "xrCore/_stl_extensions.h"
#include "../sync/xrr_item_snapshot.h"
#include <unordered_map>

class MirrorRegistry;

// CONTAINER_SNAPSHOT kind=Npc sets waiting for their mirror to come online.
// No deadline: the host sends each set once, so a timer can expire a loadout
// that is still deliverable.
class XrrNpcInventoryQueue
{
public:
    void queue(u32 host_id, xr_vector<XrrItemSnapshot> items,
               u32 money, xr_string cfg, bool stock);
    // Must run on the host's despawn edge, which precedes any re-mint of the id
    // on the same ordered stream; that is what keeps this id-keyed queue sound.
    void drop(u16 id);
    void drain(const MirrorRegistry& mirrors);
    void clear();
    bool empty() const { return m_entries.empty(); }

    // Also true for SETTLE_MS after an apply, while its items come online, so
    // the weapon arm waits for them instead of spawning a duplicate.
    bool has_pending(u16 id) const;

private:
    struct Entry {
        u32                        host_id{ 0 };
        xr_vector<XrrItemSnapshot> items;
        u32                        money{ 0 };
        xr_string                  cfg;        // trade cfg path ("" = none sent)
        bool                       stock{ false };
    };
    xr_vector<Entry> m_entries;
    // entity id -> settle deadline, Device.dwTimeGlobal ms
    std::unordered_map<u16, u32> m_settling;
};

#pragma once
#include "xrr_item_snapshot.h"

// Item facts. The host states what happened to an item entity — ITEM_SPAWN,
// ITEM_MOVE, ITEM_REMOVE, ITEM_STATE — and every peer lands the fact on its
// own copy, which lives at the same id.

struct XrrWriter;
struct XrrReader;
class  CSE_Abstract;
class  CSE_ALifeDynamicObject;
class  CObject;
class  CGameObject;
class  CPhysicsShell;
enum XrrIntentContKind : u8;

// What a parent id names, decided alike on both machines (live object, else CSE).
// Held-item facts cover every class but None; snapshots only seed a live NPC.
enum class XrrHolderClass : u8 { None, Player, Box, Corpse, LiveNpc };

struct XrrHolder
{
    XrrHolderClass          cls  { XrrHolderClass::None };
    CGameObject*            live { nullptr };   // online here and not dying
    CSE_ALifeDynamicObject* se   { nullptr };   // the offline holder's only presence

    bool is_container() const
    { return cls == XrrHolderClass::Box || cls == XrrHolderClass::Corpse; }
};
XrrHolder xrr_classify_holder(u16 id);

// The container ITEM_INTENT kind of a live object. Unlike xrr_classify_holder it
// answers Corpse for a dead peer avatar, which is lootable like any corpse.
XrrIntentContKind xrr_container_kind(CObject* obj);

// The placement tail every ITEM_SPAWN / ITEM_MOVE carries; only the free-standing
// arms read it.
struct XrrItemPlacement
{
    Fvector pos   { 0.f, 0.f, 0.f };
    Fvector angle { 0.f, 0.f, 0.f };   // o_Angle — the euler net_Spawn orients from
    bool    fixed { false };           // every physics element Fix()-ed on the host
    u32     lvid  { 0 };
    u16     gvid  { 0 };

    void write(XrrWriter& writer) const;
    void read(XrrReader& rd);          // the caller checks rd.good()
};

// The live object's, else on the host for a plain degradable item the m_data table
// vanilla bind_item / item_device restore from: single player exports no plain item's
// condition, so its CSE keeps the spawn value, and net_Spawn overrides the saved one.
float xrr_item_condition_of_se(CSE_Abstract* se, bool* from_table = nullptr);

// Prefers the live object, which is richer; the CSE fallback serves the online
// hook, which fires before the object registers in Level().Objects.
XrrItemSnapshot xrr_item_snapshot_of_se(CSE_Abstract* se, bool with_se_data = true);

// Null while the item is held, and until CPhysicItem::net_Spawn builds it,
// which is after the net_Spawn seam fires.
CPhysicsShell* xrr_item_shell(CGameObject* go);

// The id is online with no client object yet because its spawn still waits behind the
// prefetch thread, which takes wall-clock time a frame-count wait does not see.
bool xrr_client_spawn_queued(u16 id);

// An entry waits at least one frame past the seam that queued it, is retried
// each tick and dropped loudly at its deadline. apply(entry, last) returns true
// once consumed; `last` is set on the deadline frame.
struct XrrDeferred
{
    u16 id;
    u32 queued;     // Device.dwFrame
    u32 deadline;   // Device.dwFrame
};

template <class Entry, class Apply>
void xrr_drain_deferred(xr_vector<Entry>& queue, const char* what, Apply apply)
{
    const u32 now = Device.dwFrame;
    auto write_pos = queue.begin();
    for (auto read_pos = queue.begin(); read_pos != queue.end(); ++read_pos)
    {
        const bool last = now >= read_pos->deadline;
        if (now > read_pos->queued)
        {
            if (apply(*read_pos, last)) continue;
            // apply may have moved the deadline.
            if (now >= read_pos->deadline)
            {
                Msg("![xrRazom] %s: id=%u dropped after %u frames",
                    what, u32(read_pos->id), now - read_pos->queued);
                continue;
            }
        }
        if (write_pos != read_pos) *write_pos = std::move(*read_pos);
        ++write_pos;
    }
    queue.erase(write_pos, queue.end());
}

// Routine verdicts are capped, never silent.
inline bool xrr_log_budget(u32& lines, u32 cap = 20) { return lines++ < cap; }

// Logs the level's fact censuses under the reason, then zeroes them.
void xrr_item_facts_end_level(const char* reason);

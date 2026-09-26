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
// Held-item facts cover only Player/Box/Corpse; a live NPC's inventory rides snapshots.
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

// The placement tail every ITEM_SPAWN / ITEM_MOVE / JOIN_WORLD_ITEMS entry
// carries; only the free-standing arms read it.
struct XrrItemPlacement
{
    Fvector pos   { 0.f, 0.f, 0.f };
    Fvector angle { 0.f, 0.f, 0.f };   // o_Angle — the euler net_Spawn orients from
    bool    fixed { false };           // every physics element Fix()-ed on the host
    u32     lvid  { 0 };
    u16     gvid  { 0 };

    void write(XrrWriter& w) const;
    void read(XrrReader& rd);          // the caller checks rd.good()
};

// Prefers the live object, which is richer; the CSE fallback serves the online
// hook, which fires before the object registers in Level().Objects.
XrrItemSnapshot xrr_item_snapshot_of_se(CSE_Abstract* se, bool with_se_data = true);

// Null while the item is held, and until CPhysicItem::net_Spawn builds it,
// which is after the net_Spawn seam fires.
CPhysicsShell* xrr_item_shell(CGameObject* go);

// An entry waits at least one frame past the seam that queued it, is retried
// each tick and dropped loudly at its deadline. apply(entry, last) returns true
// once consumed; `last` is set on the deadline frame.
struct XrrDeferred
{
    u16 id;
    u32 queued;     // Device.dwFrame
    u32 deadline;   // Device.dwFrame
};

template <class T, class Apply>
void xrr_drain_deferred(xr_vector<T>& q, const char* what, Apply apply)
{
    const u32 now = Device.dwFrame;
    auto w = q.begin();
    for (auto r = q.begin(); r != q.end(); ++r)
    {
        const bool last = now >= r->deadline;
        if (now > r->queued)
        {
            if (apply(*r, last)) continue;
            if (last)
            {
                Msg("![xrRazom] %s: id=%u dropped after %u frames",
                    what, u32(r->id), now - r->queued);
                continue;
            }
        }
        if (w != r) *w = std::move(*r);
        ++w;
    }
    q.erase(w, q.end());
}

// Routine verdicts are capped, never silent.
inline bool xrr_log_budget(u32& lines, u32 cap = 20) { return lines++ < cap; }

// The one clear site (session end, level transition). Releases nothing:
// net_Stop/Unload destroys the entities, and releasing first could hit ids
// the player still holds.
void xrr_item_facts_clear(const char* reason);

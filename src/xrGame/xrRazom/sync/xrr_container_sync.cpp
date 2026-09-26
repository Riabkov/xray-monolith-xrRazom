#include "stdafx.h"
#include "pch_script.h"
#include "xrr_container_sync.h"
#include "xrr_entity_release.h"
#include "xrr_item_snapshot.h"
#include "xrr_item_se_data.h"
#include "xrr_mirror_map.h"
#include "xrr_trade_sync.h"
#include "xrr_item_facts.h"
#include "../ai/xrr_ai_broadcast.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_net_rpc.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_lua_call.h"
#include "Level.h"
#include "../../xrEngine/xr_object_list.h"
#include "InventoryBox.h"
#include "Inventory_item.h"
#include "entity_alive.h"
#include "GameObject.h"
#include "ai_space.h"
#include "script_engine.h"
#include "InventoryOwner.h"
#include "Inventory.h"
#include "ai_object_location.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "xrServer_Objects_ALife_Items.h"

// Deferred UI refresh
// One entry per id: another holder's fact must not steal the open panel's refresh.

struct PendingRefresh { u16 id; u32 deadline; };
static xr_vector<PendingRefresh> s_pending_refresh;

void xrr_schedule_container_refresh(u16 box_id, u32 delay_ms)
{
    const u32 deadline = Device.dwTimeGlobal + delay_ms;
    for (PendingRefresh& p : s_pending_refresh)
        if (p.id == box_id) { p.deadline = deadline; return; }
    s_pending_refresh.push_back({box_id, deadline});
}

void xrr_tick_container_refresh()
{
    if (s_pending_refresh.empty()) return;
    const u32 now = Device.dwTimeGlobal;

    // Collect first: the Lua refresh may schedule again through a fact apply.
    xr_vector<u16> due;
    for (auto it = s_pending_refresh.begin(); it != s_pending_refresh.end(); )
    {
        if (now < it->deadline) { ++it; continue; }
        due.push_back(it->id);
        it = s_pending_refresh.erase(it);
    }
    if (due.empty() || !g_pGameLevel) return;

    luabind::functor<void> fn;
    if (!ai().script_engine().functor("xrr_net_client.on_container_ui_refresh", fn)) return;
    for (u16 box_id : due)
        fn(box_id);
}

// Deferred box send (host-side)
static constexpr u32 BOX_SPAWN_DELAY_MS  = 100;
static constexpr u32 CORPSE_SEND_DELAY_MS = 250;
static constexpr u32 BOX_POLL_DEADLINE_MS = 1000;  // poll-send hard cap for treasure boxes

struct DeferredBoxSend
{
    HSteamNetConnection conn;
    u16                 box_id;
    u32                 deadline;
    u32                 earliest;    // a poll send never fires before this (the fixed-delay floor)
    u32                 min_items;   // poll readiness: m_items reached at least this count
    u8                  kind;
    bool                solicited;
    bool                poll;
};

static xr_vector<DeferredBoxSend> s_deferred_box_sends;

void xrr_schedule_deferred_box_send(HSteamNetConnection peer_conn, u16 box_id, bool solicited, u8 kind, bool poll,
                                    u32 pending_new)
{
    // The fixed delay is also a poll's floor: listeners that defer their box work
    // by a frame (CreateTimeEvent) land inside it.
    const u32 fixed = (kind == 1) ? CORPSE_SEND_DELAY_MS : BOX_SPAWN_DELAY_MS;
    const u32 delay = poll ? BOX_POLL_DEADLINE_MS : fixed;

    // For an already-stocked box, non-empty proves nothing: wait for the count to
    // grow past the pre-creation baseline.
    u32 min_items = 1;
    if (poll && pending_new && g_pGameLevel)
    {
        CObject* obj = Level().Objects.net_Find(box_id);
        if (CInventoryBox* box = obj ? smart_cast<CInventoryBox*>(obj) : nullptr)
            min_items = static_cast<u32>(box->m_items.size()) + pending_new;
    }
    s_deferred_box_sends.push_back({peer_conn, box_id, Device.dwTimeGlobal + delay,
                                    Device.dwTimeGlobal + fixed, min_items, kind, solicited, poll});
}

void xrr_tick_deferred_box_send()
{
    if (s_deferred_box_sends.empty()) return;
    const u32 now = Device.dwTimeGlobal;

    for (auto it = s_deferred_box_sends.begin(); it != s_deferred_box_sends.end(); )
    {
        bool ready = now >= it->deadline;
        if (!ready && it->poll && now >= it->earliest && g_pGameLevel)
        {
            CObject* obj = Level().Objects.net_Find(it->box_id);
            CInventoryBox* box = obj ? smart_cast<CInventoryBox*>(obj) : nullptr;
            if (box && static_cast<u32>(box->m_items.size()) >= it->min_items)
                ready = true;
        }
        if (ready)
        {
            xrr_send_container_snapshot(it->conn,
                                        it->kind == 1 ? XrrSnapKind::Corpse : XrrSnapKind::Box,
                                        it->box_id,
                                        it->solicited ? XRR_SNAP_SOLICITED : u8(0));
            it = s_deferred_box_sends.erase(it);
        }
        else
            ++it;
    }
}

// Deferred item property queue

struct PendingItemProps
{
    u16             item_id;
    u16             container_id;   // u16(-1) unless spawned into a box/corpse
    u32             deadline;
    XrrItemSnapshot snap;
};

static xr_vector<PendingItemProps> s_pending_props;

void xrr_defer_item_props(u16 item_id, XrrItemSnapshot snap, u16 container_id,
                          u32 deadline_ms)
{
    // The se_object blob must reach the CSE before the object comes online and its
    // binder runs; the deferred apply_to touches engine state only.
    snap.apply_se_data_to_cse(item_id);

    PendingItemProps p;
    p.item_id      = item_id;
    p.container_id = container_id;
    p.deadline     = Device.dwTimeGlobal + deadline_ms;
    p.snap         = std::move(snap);
    s_pending_props.push_back(std::move(p));
}

void xrr_tick_pending_item_props()
{
    if (s_pending_props.empty()) return;
    const u32 now = Device.dwTimeGlobal;

    auto write = s_pending_props.begin();
    for (auto read = s_pending_props.begin(); read != s_pending_props.end(); ++read)
    {
        // A destroy-flagged occupant is a leftover whose CObject outlived an online
        // release (join stalls), not this id's wearer.
        CObject* obj = Level().Objects.net_Find(read->item_id);
        if (obj && obj->getDestroy())
            obj = nullptr;
        if (!obj)
        {
            if (now <= read->deadline)
            {
                if (write != read) *write = std::move(*read);
                ++write;
            }
            else
                Msg("![xrRazom] pending item props EXPIRED: id=%u sec=%s cont=%u — "
                    "object never came online, client-only fields lost",
                    read->item_id, read->snap.section.c_str(), read->container_id);
            continue;
        }

        // An entry can wait ~120 s, long enough for its id to be freed and re-minted.
        if (!read->snap.section.empty()
            && xr_strcmp(obj->cNameSect().c_str(), read->snap.section.c_str()) != 0)
        {
            Msg("![xrRazom] pending item props DROPPED: id=%u captured as %s but %s wears "
                "that id now — recycled id",
                read->item_id, read->snap.section.c_str(), obj->cNameSect().c_str());
            continue;
        }

        if (CInventoryItem* itm = smart_cast<CInventoryItem*>(obj))
            read->snap.apply_to(itm);
    }
    s_pending_props.erase(write, s_pending_props.end());
}

static void container_release_item(u16 item_id)
{
    xrr_release_entity(item_id);
}

// The CSE, not getDestroy() or m_items: a taken item is transferred, not
// destroyed, and m_items lags a frame behind the ID_Parent rewrite.
static bool cse_child_of(u16 item_id, u16 cont_id)
{
    // The engine NPC bolt has no alife-registry entry but a real, parented CSE.
    CSE_Abstract* se = xrr_server_entity(item_id);
    return se && se->ID_Parent == cont_id;
}

// CONTAINER_SNAPSHOT reassembly + dispatch (peer-side)
// The reconcile is destructive, so chunks accumulate until the FINAL flag.

namespace {
    xr_map<u64, xr_vector<XrrItemSnapshot>> s_snapshot_chunks;
}

void xrr_receive_container_snapshot(lua_State* L, XrrReader& rd)
{
    if (!g_pGameLevel) return;

    const u8  kind_b  = rd.r_u8();
    const u8  flags   = rd.r_u8();
    const u32 cont_id = rd.r_u32();
    const u16 count   = rd.r_u16();
    if (!rd.good() || kind_b > static_cast<u8>(XrrSnapKind::Npc))
        return;

    const u64 key = (static_cast<u64>(kind_b) << 32) | cont_id;
    xr_vector<XrrItemSnapshot>& pending = s_snapshot_chunks[key];
    for (u16 i = 0; i < count; ++i)
    {
        XrrItemSnapshot s;
        if (!s.read(rd)) break;
        if (s.section.empty()) continue;          // placeholder slot (null box item)
        pending.push_back(std::move(s));
    }
    if (!(flags & XRR_SNAP_FINAL))
        return;

    xr_vector<XrrItemSnapshot> items;
    items.swap(pending);
    s_snapshot_chunks.erase(key);

    u32 money = 0;
    if (kind_b != static_cast<u8>(XrrSnapKind::Box) && rd.good() && (rd.end - rd.p) >= 4)
        money = rd.r_u32();
    XrrStrView cfg{};
    if (kind_b == static_cast<u8>(XrrSnapKind::Npc) && rd.good())
        cfg = rd.r_str();

    const bool solicited = (flags & XRR_SNAP_SOLICITED) != 0;
    const s32  total     = static_cast<s32>(items.size());
    Msg("[xrRazom] recv_container_snapshot: kind=%u id=%u items=%d flags=0x%02X",
        kind_b, cont_id, total, flags);

    switch (static_cast<XrrSnapKind>(kind_b))
    {
    case XrrSnapKind::Box:
    {
        const u16 local_id = static_cast<u16>(cont_id);
        xrr_reconcile_set(XrrSnapKind::Box, local_id, items, 0);

        // Don't latch an empty box as synced: a treasure that arrived empty
        // (lost a materialization race) must stay re-requestable on next open.
        if (solicited && total > 0)
            xrr_mark_container_synced(static_cast<u16>(cont_id));
        if ((flags & XRR_SNAP_TREASURE) && total > 0)
        {
            lua_pushnumber(L, cont_id);
            xrr_lua_call_safe(L, "xrr_on_treasure_box_received", 1);
        }
        break;
    }
    case XrrSnapKind::Corpse:
    {
        xrr_reconcile_set(XrrSnapKind::Corpse, static_cast<u16>(cont_id), items, money);
        if (solicited)
            xrr_mark_container_synced(static_cast<u16>(cont_id));
        break;
    }
    case XrrSnapKind::Npc:
        xrr_npc_snapshot_arrived(cont_id, std::move(items), money,
                                 cfg.ptr, cfg.len,
                                 (flags & XRR_SNAP_CORRECTIVE) != 0,
                                 (flags & XRR_SNAP_STOCK) != 0);
        break;
    }
}

namespace {

// A join sweep reconciles a stash from empty and must not log a line per item.
constexpr u32 XRR_DIAG_MAX_LINES = 24;

// The census trusts the item's CSE parent, not the client list, which keeps an
// entry for a frame after a transfer. ruck_out collects the Npc release scope.
void collect_peer_item_ids(CObject* cont_obj, XrrSnapKind kind, u16 cont_id,
                           xr_vector<u16>& out, xr_set<u16>& ruck_out)
{
    auto qualify = [&](u16 id, CObject* obj) -> bool
    {
        CInventoryItem* itm = obj ? smart_cast<CInventoryItem*>(obj) : nullptr;
        if (!itm)
            return false;
        // Not the registry: an NPC-bolt copy is a CSE child with no registry entry.
        CSE_Abstract* se = xrr_server_entity(id);
        return se && se->ID_Parent == cont_id;
    };

    if (kind == XrrSnapKind::Box)
    {
        CInventoryBox* box = smart_cast<CInventoryBox*>(cont_obj);
        if (!box) return;
        for (u16 item_id : box->m_items)
            if (qualify(item_id, Level().Objects.net_Find(item_id)))
                out.push_back(item_id);
        return;
    }

    CInventoryOwner* owner = smart_cast<CInventoryOwner*>(cont_obj);
    if (!owner) return;
    for (PIItem item : owner->inventory().m_all)
    {
        if (!item) continue;
        if (kind == XrrSnapKind::Npc && item->IsInvalid()) continue;
        const u16 id = static_cast<u16>(item->object().ID());
        if (qualify(id, &item->object())) out.push_back(id);
    }
    if (kind == XrrSnapKind::Npc)
        for (PIItem item : owner->inventory().m_ruck)
        {
            if (!item || item->IsInvalid()) continue;
            ruck_out.insert(static_cast<u16>(item->object().ID()));
        }
}

pcstr section_of(u16 id)
{
    CObject* obj = Level().Objects.net_Find(id);
    CInventoryItem* itm = obj ? smart_cast<CInventoryItem*>(obj) : nullptr;
    return itm ? itm->object().cNameSect().c_str() : "";
}

} // namespace

// A box offline on this machine keeps its contents on the CSE, so apply there: a
// parked set would race the fact channel.
static void reconcile_box_cse(u16 local_id, const xr_vector<XrrItemSnapshot>& host_items)
{
    // The non-const objects() overload is protected.
    const CALifeSimulator* alife = ai().get_alife();
    CSE_ALifeInventoryBox* box = alife
        ? smart_cast<CSE_ALifeInventoryBox*>(alife->objects().object(local_id, true))
        : nullptr;
    if (!box)
    {
        Msg("![xrRazom] reconcile_set: not found id=%u kind=%u",
            local_id, static_cast<u8>(XrrSnapKind::Box));
        return;
    }
    if (box->m_bOnline)
    {
        // add_online is mid-flight: releasing a child would GE_DESTROY an id whose
        // CObject does not exist yet. The open backstop re-seeds the box.
        Msg("![xrRazom] reconcile_set: id=%u box materialising — set dropped", local_id);
        return;
    }

    // Releasing a child detaches it from this very vector — iterate a copy.
    const xr_vector<ALife::_OBJECT_ID> existing = box->children;
    for (u16 child_id : existing)
        xrr_release_entity(child_id);

    u32 spawned = 0;
    for (const XrrItemSnapshot& s : host_items)
    {
        if (s.section.empty()) continue;
        const u16 adopt = xrr_adopt_host_id(s.item_id, s.section.c_str());
        CSE_Abstract* se = xrr_spawn_item_with_snapshot(const_cast<CALifeSimulator*>(alife), s,
                                                        box->o_Position, box->m_tNodeID,
                                                        box->m_tGraphID, local_id, adopt);
        if (!se)
        {
            Msg("![xrRazom] reconcile_set: OFFLINE spawn FAILED sec=%s", s.section.c_str());
            continue;
        }
        // Host-authoritative content — never into the peer's save.
        if (CSE_ALifeObject* ao = smart_cast<CSE_ALifeObject*>(se))
            ao->m_flags.set(CSE_ALifeObject::flCanSave, FALSE);
        // No xrr_defer_item_props: no client object is coming for an offline child.
        s.apply_se_data_to_cse(static_cast<u16>(se->ID));
        ++spawned;
    }

    Msg("[xrRazom] reconcile_set: OFFLINE CSE apply id=%u released=%u spawned=%u",
        local_id, static_cast<u32>(existing.size()), spawned);
}

void xrr_reconcile_set(XrrSnapKind kind, u16 local_id,
                       xr_vector<XrrItemSnapshot>& host_items, u32 money,
                       xr_vector<u16>* out_spawned)
{
    const bool is_owner = kind != XrrSnapKind::Box;  // Corpse + Npc iterate CInventoryOwner

    CObject* cont_obj = Level().Objects.net_Find(local_id);
    if (!cont_obj)
    {
        if (kind == XrrSnapKind::Box)
            reconcile_box_cse(local_id, host_items);
        else
            Msg("![xrRazom] reconcile_set: not found id=%u kind=%u",
                local_id, static_cast<u8>(kind));
        return;
    }

    if (is_owner && !smart_cast<CInventoryOwner*>(cont_obj))
    {
        Msg("![xrRazom] reconcile_set: not CInventoryOwner id=%u", local_id);
        return;
    }
    if (!is_owner && !smart_cast<CInventoryBox*>(cont_obj))
    {
        Msg("![xrRazom] reconcile_set: not CInventoryBox id=%u", local_id);
        return;
    }

    xr_vector<u16>  peer_ids;
    xr_set<u16>     ruck_ids;     // Npc only: the subset the release scope owns
    collect_peer_item_ids(cont_obj, kind, local_id, peer_ids, ruck_ids);

    // In-flight spawns count as present, or two snapshots drained back-to-back
    // double-spawn every item.
    xr_set<u16> pending_ids;
    {
        xr_set<u16> live_ids;
        for (u16 id : peer_ids) live_ids.insert(id);
        for (PendingItemProps& p : s_pending_props)
        {
            if (p.container_id != local_id) continue;
            if (live_ids.count(p.item_id)) continue;
            peer_ids.push_back(p.item_id);
            pending_ids.insert(p.item_id);
        }
    }

    xr_map<u16, xr_string> peer_sec;
    for (u16 id : peer_ids)
    {
        if (pending_ids.count(id))
        {
            for (const PendingItemProps& p : s_pending_props)
                if (p.item_id == id) { peer_sec[id] = p.snap.section; break; }
        }
        else
            peer_sec[id] = section_of(id);
    }

    CGameObject* go = smart_cast<CGameObject*>(cont_obj);
    Fvector pos  = cont_obj->Position();
    u32     lvid = go ? go->ai_location().level_vertex_id() : 0;
    u16     gvid = go ? go->ai_location().game_vertex_id() : 0;

    u32 kept = 0, spawned = 0, released = 0, fuzzy = 0, adopt_fail = 0;
    u32 slotted = 0, spawn_fail = 0;

    // Captured before the matchers mutate host_items; the surplus diag reads it.
    xr_set<u16> host_named_local;
    for (const XrrItemSnapshot& s : host_items)
    {
        if (s.item_id == u16(-1)) continue;
        host_named_local.insert(s.item_id);
    }

    // The id the host names IS the local id.
    xr_set<u16>  matched_peer;
    xr_vector<XrrItemSnapshot*> unmatched_host;
    unmatched_host.reserve(host_items.size());

    for (XrrItemSnapshot& s : host_items)
    {
        u16 want = u16(-1);
        if (s.item_id != u16(-1))
        {
            auto sec_it = peer_sec.find(s.item_id);
            if (sec_it != peer_sec.end() && !matched_peer.count(s.item_id)
                && xr_strcmp(sec_it->second.c_str(), s.section.c_str()) == 0)
                want = s.item_id;
        }
        if (want == u16(-1)) { unmatched_host.push_back(&s); continue; }

        matched_peer.insert(want);
        ++kept;
        if (pending_ids.count(want))
        {
            for (PendingItemProps& p : s_pending_props)
                if (p.item_id == want) { p.snap = s; break; }
            continue;
        }
        if (kind == XrrSnapKind::Npc && !ruck_ids.count(want))
        {
            // Outside the release scope the mirror-weapon stream owns the slots.
            ++slotted;
            continue;
        }
        CObject* obj = Level().Objects.net_Find(want);
        if (CInventoryItem* itm = obj ? smart_cast<CInventoryItem*>(obj) : nullptr)
            s.apply_to(itm);
    }

    // Silent when nothing matched: a from-empty join sweep, where it says nothing.
    if (!unmatched_host.empty() && unmatched_host.size() < host_items.size())
    {
        Msg("[xrRazom][diag] unmatched-by-id id=%u: %u of %u host entries",
            local_id, static_cast<u32>(unmatched_host.size()),
            static_cast<u32>(host_items.size()));
        u32 n = 0;
        for (XrrItemSnapshot* s : unmatched_host)
        {
            if (n++ >= XRR_DIAG_MAX_LINES)
            {
                Msg("[xrRazom][diag]   (+%u more unmatched)",
                    static_cast<u32>(unmatched_host.size()) - XRR_DIAG_MAX_LINES);
                break;
            }
            const CALifeSimulator* al = ai().get_alife();
            CSE_Abstract* se = (al && s->item_id != u16(-1))
                ? al->objects().object(s->item_id, true) : nullptr;
            Msg("[xrRazom][diag]   unmatched host_id=%u sec=%s local_cse=%s local_parent=%u",
                s->item_id, s->section.c_str(),
                se ? se->s_name.c_str() : "<none>", se ? se->ID_Parent : u16(-1));
        }
    }

    // Section fallback only for a snapshot the host could not name: a named id
    // that failed to pair is a new host entity, and mis-pairing it onto a stale
    // local ghost is permanent.
    for (XrrItemSnapshot* s : unmatched_host)
    {
        if (s->item_id != u16(-1)) continue;
        u16 want = u16(-1);
        for (u16 id : peer_ids)
        {
            if (matched_peer.count(id)) continue;
            // Npc: fuzzy candidates come from the release scope only — a slotted
            // item is never trade stock. Pending spawns stay eligible.
            if (kind == XrrSnapKind::Npc && !ruck_ids.count(id) && !pending_ids.count(id))
                continue;
            auto sec_it = peer_sec.find(id);
            if (sec_it == peer_sec.end()) continue;
            if (xr_strcmp(sec_it->second.c_str(), s->section.c_str()) != 0) continue;
            want = id;
            break;
        }
        if (want == u16(-1)) continue;

        matched_peer.insert(want);
        ++kept; ++fuzzy;
        Msg("![xrRazom][possess] reconcile FUZZY: [%s] host id %u matched local %u in container %u",
            s->section.c_str(), s->item_id, want, local_id);
        if (pending_ids.count(want))
        {
            for (PendingItemProps& p : s_pending_props)
                if (p.item_id == want) { p.snap = *s; break; }
        }
        else
        {
            CObject* obj = Level().Objects.net_Find(want);
            if (CInventoryItem* itm = obj ? smart_cast<CInventoryItem*>(obj) : nullptr)
                s->apply_to(itm);
        }
        // Consumed either way: the spawn arm skips an empty section.
        s->section.clear();
    }

    // Must run before the surplus release. A failed adopt keeps the fresh mint:
    // lootable, but a take of it is refused. The deadline outlasts join stalls
    // yet must exist — a pending entry counts as present and would block a respawn.
    constexpr u32 RECONCILE_ITEM_PROPS_DEADLINE_MS = 120000;
    for (XrrItemSnapshot* s : unmatched_host)
    {
        if (s->section.empty()) continue;                    // consumed by the fuzzy pass
        CALifeSimulator* alife = const_cast<CALifeSimulator*>(ai().get_alife());
        const u16 adopt = xrr_adopt_host_id(s->item_id, s->section.c_str());
        if (adopt == u16(-1) && s->item_id != u16(-1)) ++adopt_fail;
        CSE_Abstract* se = xrr_spawn_item_with_snapshot(alife, *s, pos, lvid, gvid,
                                                        local_id, adopt);
        if (!se)
        {
            ++spawn_fail;
            Msg("![xrRazom] reconcile_set: SPAWN FAILED sec=%s", s->section.c_str());
            continue;
        }
        ++spawned;
        if (out_spawned)
            out_spawned->push_back(se->ID);
        // Never into the peer's save: a saved copy would squat the ids the host's
        // next snapshot adopts. can_save() is per child; the box still persists.
        if (CSE_ALifeObject* ao = smart_cast<CSE_ALifeObject*>(se))
            ao->m_flags.set(CSE_ALifeObject::flCanSave, FALSE);
        // In the container but nameless to the host, and no counter records it.
        if (adopt != u16(-1) && se->ID != adopt)
            Msg("![xrRazom] reconcile_set: adopt %u granted but spawn took %u (sec=%s into=%u)",
                adopt, static_cast<u32>(se->ID), s->section.c_str(), local_id);
        xrr_defer_item_props(se->ID, std::move(*s), local_id,
                             RECONCILE_ITEM_PROPS_DEADLINE_MS);
    }

    // Never release a pending id: its client spawn is in flight (async-destroy
    // re-selection CTD); the next reconcile heals it. Npc releases only ruck ids,
    // through the same release: its reject runs DropItem ahead of the destroy.
    for (u16 id : peer_ids)
    {
        if (matched_peer.count(id)) continue;
        if (pending_ids.count(id)) continue;
        if (kind == XrrSnapKind::Npc && !ruck_ids.count(id)) continue;

        if (released < XRR_DIAG_MAX_LINES)
        {
            auto sec_it = peer_sec.find(id);
            CSE_Abstract* se = xrr_server_entity(id);
            Msg("[xrRazom][diag]   surplus release id=%u sec=%s parent=%u why=%s from=%u",
                id,
                sec_it != peer_sec.end() && !sec_it->second.empty()
                    ? sec_it->second.c_str() : "<none>",
                se ? se->ID_Parent : u16(-1),
                // named-not-paired: the section check refused a named id, so the
                // spawn arm duplicated it.
                host_named_local.count(id) ? "named-not-paired" : "not-in-host-set",
                local_id);
        }
        else if (released == XRR_DIAG_MAX_LINES)
            Msg("[xrRazom][diag]   (+more surplus releases, capped at %u)", XRR_DIAG_MAX_LINES);

        container_release_item(id);
        ++released;
    }

    if (kind == XrrSnapKind::Corpse)
    {
        if (CInventoryOwner* owner = smart_cast<CInventoryOwner*>(cont_obj))
        {
            if (owner->get_money() != money)
                owner->set_money(money, false);
        }
        if (go)
        {
            luabind::functor<void> fn;
            if (ai().script_engine().functor("se_save_var", fn))
                fn(local_id, go->cName().c_str(), "death_dropped", true);
        }
    }
    else if (kind == XrrSnapKind::Npc)
    {
        if (CInventoryOwner* owner = smart_cast<CInventoryOwner*>(cont_obj))
            owner->set_money(money, false);
    }

    xrr_schedule_container_refresh(local_id);

    Msg("[xrRazom] reconcile_set: kind=%u id=%u kept=%u spawned=%u spawn_fail=%u released=%u "
        "pending=%u fuzzy=%u adopt_fail=%u slotted=%u money=%u",
        static_cast<u8>(kind), local_id, kept, spawned, spawn_fail, released,
        static_cast<u32>(pending_ids.size()), fuzzy, adopt_fail, slotted,
        kind == XrrSnapKind::Box ? 0 : money);
}

// Deferred corpse broadcast (host-side)

struct DeferredCorpseBroadcast
{
    u16 npc_id;
    u32 deadline;
};

static xr_vector<DeferredCorpseBroadcast> s_deferred_corpse_broadcasts;

void xrr_schedule_corpse_broadcast(u16 npc_id)
{
    for (const auto& e : s_deferred_corpse_broadcasts)
        if (e.npc_id == npc_id) return;
    s_deferred_corpse_broadcasts.push_back({npc_id, Device.dwTimeGlobal + CORPSE_SEND_DELAY_MS});
}

void xrr_tick_deferred_corpse_broadcast()
{
    if (s_deferred_corpse_broadcasts.empty()) return;
    const u32 now = Device.dwTimeGlobal;

    for (auto it = s_deferred_corpse_broadcasts.begin(); it != s_deferred_corpse_broadcasts.end(); )
    {
        if (now >= it->deadline)
        {
            xrr_broadcast_container_snapshot(it->npc_id, XrrSnapKind::Corpse);
            it = s_deferred_corpse_broadcasts.erase(it);
        }
        else
            ++it;
    }
}

// Deferred runtime-NPC inventory broadcast (host-side)
// A settle window, not a count: a fresh sim mint grows its loadout over its
// first seconds. The deadline caps a loadout that keeps trickling.
static constexpr u32 NPC_SNAPSHOT_SETTLE_MS   = 600;
static constexpr u32 NPC_SNAPSHOT_DEADLINE_MS = 3000;

struct DeferredNpcSnapshot { u16 npc_id; u32 deadline; u32 last_count; u32 last_change; };
static xr_vector<DeferredNpcSnapshot> s_deferred_npc_snapshots;

void xrr_schedule_npc_snapshot(u16 npc_id)
{
    for (const auto& e : s_deferred_npc_snapshots)
        if (e.npc_id == npc_id) return;
    const u32 now = Device.dwTimeGlobal;
    s_deferred_npc_snapshots.push_back({npc_id, now + NPC_SNAPSHOT_DEADLINE_MS, 0, now});
}

void xrr_tick_deferred_npc_snapshots()
{
    if (s_deferred_npc_snapshots.empty()) return;
    if (!g_pGameLevel) return;
    const u32 now = Device.dwTimeGlobal;

    for (auto it = s_deferred_npc_snapshots.begin(); it != s_deferred_npc_snapshots.end(); )
    {
        CObject* obj = Level().Objects.net_Find(it->npc_id);
        CInventoryOwner* owner = obj ? smart_cast<CInventoryOwner*>(obj) : nullptr;
        if (!owner || obj->getDestroy())
        {
            // Died or went offline; the corpse / re-online paths own it now.
            it = s_deferred_npc_snapshots.erase(it);
            continue;
        }

        const u32 count = static_cast<u32>(owner->inventory().m_all.size());
        if (count != it->last_count)
        {
            it->last_count  = count;
            it->last_change = now;
        }
        const bool ready = now >= it->deadline
            || (count > 0 && now - it->last_change >= NPC_SNAPSHOT_SETTLE_MS);
        if (!ready) { ++it; continue; }

        if (count > 0)
            xrr_broadcast_container_snapshot(it->npc_id, XrrSnapKind::Npc, /*npc_full_list=*/true);
        it = s_deferred_npc_snapshots.erase(it);
    }
}

// Synced-container tracking (peer-side)
// A TTL, not a latch: the open-time re-request is a missed update's only self-heal.
static constexpr u32 CONTAINER_SYNC_TTL_MS = 5000;
static xr_map<u16, u32> s_synced_containers;   // wire id → solicited-reply time

void xrr_mark_container_synced(u16 box_id)    { s_synced_containers[box_id] = Device.dwTimeGlobal; }
bool xrr_is_container_synced(u16 box_id)
{
    auto it = s_synced_containers.find(box_id);
    if (it == s_synced_containers.end()) return false;
    if (Device.dwTimeGlobal - it->second < CONTAINER_SYNC_TTL_MS) return true;
    s_synced_containers.erase(it);
    return false;
}
void xrr_clear_synced_containers()            { s_synced_containers.clear(); s_deferred_box_sends.clear(); s_deferred_corpse_broadcasts.clear(); s_deferred_npc_snapshots.clear(); s_snapshot_chunks.clear(); s_pending_refresh.clear(); }

// Self-gating, so the UI caller carries no session logic.
void xrr_request_container_open(u16 container_local_id, bool is_corpse)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active() || mgr->is_host()) return;

    if (is_corpse)
    {
        CObject* obj = g_pGameLevel ? Level().Objects.net_Find(container_local_id) : nullptr;
        CEntityAlive* ea = obj ? smart_cast<CEntityAlive*>(obj) : nullptr;
        Msg("[xrRazom] StartCarBody(corpse): other_id=%u alive=%d",
            container_local_id, ea ? (ea->g_Alive() ? 1 : 0) : -1);
    }

    xrr_request_container_contents(container_local_id, is_corpse ? 1 : 0);
}

void xrr_request_container_contents(u16 id, u8 kind)
{
    Msg("[xrRazom] request_container_contents ENTER: id=%u kind=%u", id, kind);

    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr) return;

    if (xrr_is_container_synced(id))
    {
        Msg("[xrRazom] request_container_contents: BLOCKED by synced flag id=%u kind=%u",
            id, kind);
        return;
    }

    Msg("[xrRazom] request_container_contents: sending id=%u kind=%u", id, kind);
    XrrWriter w;
    w.w_u8(kind);
    w.w_u32(id);
    mgr->send_to_host_reliable(XrrMsgType::CONTAINER_OPEN, w.buf);

    // At request time too: one open can arrive through both StartCarBody and the
    // Lua physic_object_on_use seam.
    xrr_mark_container_synced(id);
}

void xrr_send_container_snapshot(HSteamNetConnection peer_conn, XrrSnapKind kind,
                                 u16 id, u8 flags, bool npc_full_list)
{
    if (!g_pGameLevel) return;
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host()) return;

    CObject* obj = Level().Objects.net_Find(id);
    if (!obj && kind != XrrSnapKind::Box)
    {
        Msg("![xrRazom] send_container_snapshot: object not found id=%u kind=%u",
            id, static_cast<u8>(kind));
        return;
    }

    CInventoryBox*   box    = nullptr;
    CSE_ALifeInventoryBox* box_se = nullptr;   // set instead of `box` when offline here
    CInventoryOwner* owner  = nullptr;
    if (kind == XrrSnapKind::Box)
    {
        box = obj ? smart_cast<CInventoryBox*>(obj) : nullptr;
        // Offline here, the box keeps its contents on the CSE; the machines sweep
        // independently, so a peer opening it is routine.
        if (!box && !obj)
            if (const CALifeSimulator* alife = ai().get_alife())
                box_se = smart_cast<CSE_ALifeInventoryBox*>(alife->objects().object(id, true));
        if (!box && !box_se)
        {
            Msg("![xrRazom] send_container_snapshot: not a box id=%u", id);
            return;
        }
        // Derived here, not passed in, so no send path can drop it.
        if (xrr_lua_call_bool(ai().script_engine().lua(), "xrr_is_treasure_box", id))
            flags |= XRR_SNAP_TREASURE;
    }
    else
    {
        owner = smart_cast<CInventoryOwner*>(obj);
        if (!owner)
        {
            Msg("![xrRazom] send_container_snapshot: not an inventory owner id=%u", id);
            return;
        }
    }

    xr_string cfg;
    if (kind == XrrSnapKind::Npc)
    {
        if (!npc_full_list)
            flags |= XRR_SNAP_STOCK;

        // The trader's trade cfg path; full-list mirrors keep their local fallback.
        if (!npc_full_list)
            if (lua_State* L = mgr->lua_state())
            {
                lua_getglobal(L, "xrr_get_trader_cfg");
                if (lua_isfunction(L, -1))
                {
                    lua_pushnumber(L, id);
                    if (xrr_lua_pcall(L, 1, 1, "xrr_get_trader_cfg"))
                    {
                        if (lua_isstring(L, -1))
                            cfg = lua_tostring(L, -1);
                        lua_pop(L, 1);
                    }
                }
                else
                    lua_pop(L, 1);
            }
    }

    XrrWriter w;
    u16 chunk_count = 0;
    u32 total = 0;
    u32 chunks = 0;
    size_t flags_pos = 0, count_pos = 0;

    auto begin_chunk = [&]() {
        w.buf.clear();
        w.w_u8(static_cast<u8>(kind));
        flags_pos = w.buf.size();
        w.w_u8(static_cast<u8>(flags & ~XRR_SNAP_FINAL));
        w.w_u32(id);
        count_pos = w.buf.size();
        w.w_u16(0);              // count placeholder
        chunk_count = 0;
    };
    auto flush_chunk = [&](bool last) {
        if (last)
            w.buf[flags_pos] |= XRR_SNAP_FINAL;
        memcpy(&w.buf[count_pos], &chunk_count, sizeof(u16));
        mgr->send_rpc_to_conn(peer_conn, XrrMsgType::CONTAINER_SNAPSHOT, w.buf);
        ++chunks;
    };
    auto emit_snapshot = [&](const XrrItemSnapshot& snap) {
        if (w.buf.size() > XRR_BULK_CHUNK_BYTES - 256)
        {
            flush_chunk(false);
            begin_chunk();
        }
        snap.write(w);
        ++chunk_count;
        ++total;
    };

    begin_chunk();

    // Parts are minted only for the peer's LOOK (a solicited send), when condition
    // has settled. Unsolicited sends are post-mutation settles; a roll there runs
    // ahead of vanilla, and with WPO-class mods it is permanent.
    const bool serving_a_look = (flags & XRR_SNAP_SOLICITED) != 0;

    if (kind == XrrSnapKind::Box && box_se)
    {
        // No xrr_mint_parts_on_look: it operates on live items, and an offline
        // box has none — the parts blob already on the CSE is what ships.
        for (u16 child_id : box_se->children)
        {
            if (CSE_Abstract* child = xrr_server_entity(child_id))
                emit_snapshot(xrr_item_snapshot_of_se(child));
        }
        flush_chunk(true);
    }
    else if (kind == XrrSnapKind::Box)
    {
        for (u16 item_id : box->m_items)
        {
            if (serving_a_look) xrr_mint_parts_on_look(item_id);
            CObject* itm_obj = Level().Objects.net_Find(item_id);
            CInventoryItem* itm = itm_obj ? smart_cast<CInventoryItem*>(itm_obj) : nullptr;
            // A null item writes an empty section, which the peer's parse skips.
            emit_snapshot(XrrItemSnapshot::from_item(itm));
        }
        flush_chunk(true);
    }
    else if (kind == XrrSnapKind::Corpse)
    {
        for (PIItem item : owner->inventory().m_all)
        {
            if (!item || item->IsInvalid()) continue;
            if (serving_a_look) xrr_mint_parts_on_look(item->object().ID());
            emit_snapshot(XrrItemSnapshot::from_item(item));
        }
        w.w_u32(static_cast<u32>(owner->get_money()));   // owner tail, final chunk only
        flush_chunk(true);
    }
    else // Npc
    {
        // Trade stock is the ruck: the equipped weapon belongs to the mirror-weapon
        // stream. m_all only for the join sweep, where the mirror spawns empty.
        const TIItemContainer& list = npc_full_list ? owner->inventory().m_all
                                                    : owner->inventory().m_ruck;
        for (PIItem item : list)
        {
            if (!item || item->IsInvalid()) continue;
            if (serving_a_look) xrr_mint_parts_on_look(item->object().ID());
            emit_snapshot(XrrItemSnapshot::from_item(item));
        }
        w.w_u32(static_cast<u32>(owner->get_money()));   // owner tail, final chunk only
        w.w_str(cfg.c_str());
        flush_chunk(true);

        // A restock must reach exactly the peers holding a copy — full-list sends
        // too, the only way most traders reach a peer.
        xrr_trade_note_stock_recipient(id, peer_conn);
    }

    Msg("[xrRazom] send_container_snapshot: id=%u kind=%u flags=0x%02X items=%u chunks=%u",
        id, static_cast<u8>(kind), flags, total, chunks);
}

void xrr_broadcast_container_snapshot(u16 id, XrrSnapKind kind, bool npc_full_list)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host()) return;
    XrrPlayerManager* pm = mgr->get_player_manager();
    if (!pm || pm->peers().empty()) return;

    // A peer not yet ready still has its ghost statics on the ids these contents
    // name, so every adopt would refuse. The join bundle re-sends this later.
    u32 sent = 0, skipped = 0;
    for (const auto& p : pm->peers())
    {
        if (!pm->is_ready(p.netid)) { ++skipped; continue; }
        xrr_send_container_snapshot(p.conn, kind, id, /*flags=*/0, npc_full_list);
        ++sent;
    }
    Msg("[xrRazom] broadcast_container_snapshot: id=%u kind=%u peers=%u skipped_joining=%u",
        id, static_cast<u8>(kind), sent, skipped);
}

#include "stdafx.h"
#include "pch_script.h"
#include "xrr_container_sync.h"
#include "xrr_entity_release.h"
#include "xrr_item_snapshot.h"
#include "xrr_item_se_data.h"
#include "xrr_trade_sync.h"
#include "xrr_item_facts.h"
#include "xrr_item_facts_host.h"
#include "xrr_possession.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_net_rpc.h"
#include "../net/xrr_dispatch_ctx.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_lua_call.h"
#include "../core/xrr_engine_bridge.h"
#include "../core/xrr_lifetime.h"
#include "Level.h"
#include "Actor.h"
#include "../../xrEngine/xr_object_list.h"
#include "InventoryBox.h"
#include "Inventory_item.h"
#include "GameObject.h"
#include "entity_alive.h"
#include "ai_space.h"
#include "script_engine.h"
#include "InventoryOwner.h"
#include "Inventory.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "xrServer_Objects_ALife_Items.h"

// Deferred UI refresh
// One entry per id: another holder's fact must not steal the open panel's refresh.

struct PendingRefresh { u16 id; u32 deadline; };

struct PendingItemProps
{
    u16             item_id;
    u16             container_id;   // u16(-1) unless spawned into a box/corpse
    u32             deadline;
    XrrItemSnapshot snap;
};

struct ContainerSyncLevelState
{
    xr_vector<PendingRefresh>   pending_refresh;
    xr_vector<PendingItemProps> pending_props;
};
static XrrPerLevel<ContainerSyncLevelState> s_level;

void xrr_schedule_container_refresh(u16 box_id, u32 delay_ms)
{
    const u32 deadline = Device.dwTimeGlobal + delay_ms;
    for (PendingRefresh& pending : s_level->pending_refresh)
        if (pending.id == box_id) { pending.deadline = deadline; return; }
    s_level->pending_refresh.push_back({box_id, deadline});
}

void xrr_tick_container_refresh()
{
    if (s_level->pending_refresh.empty()) return;
    const u32 now = Device.dwTimeGlobal;

    // Collect first: the Lua refresh may schedule again through a fact apply.
    xr_vector<u16> due;
    for (auto it = s_level->pending_refresh.begin(); it != s_level->pending_refresh.end(); )
    {
        if (now < it->deadline) { ++it; continue; }
        due.push_back(it->id);
        it = s_level->pending_refresh.erase(it);
    }
    if (due.empty() || !g_pGameLevel) return;

    luabind::functor<void> fn;
    if (!ai().script_engine().functor("xrr_net_client.on_container_ui_refresh", fn)) return;
    for (u16 box_id : due)
        fn(box_id);
}

// Deferred box / corpse reply (host-side)
// Box listeners that defer their work (CreateTimeEvent with delay 0, e.g. Perk-Based
// Artefacts' artefact cull) run a frame or two after the open, whatever the frame rate.
static constexpr u32 BOX_SETTLE_FRAMES     = 3;
static constexpr u32 CORPSE_SEND_DELAY_MS  = 250;
static constexpr u32 BOX_SEND_DEADLINE_MS  = 1000;

struct DeferredBoxSend
{
    HSteamNetConnection conn;
    u16                 box_id;
    u32                 deadline;
    u32                 earliest;        // ms floor (corpse)
    u32                 earliest_frame;  // frame floor (box)
    u32                 min_items;       // poll readiness: m_items reached at least this count
    u8                  kind;
    bool                poll;
};

struct DeferredTraderReady
{
    u16                 npc_id;
    HSteamNetConnection requester;
    u32                 deadline;
};

struct HostContainerSyncLevelState
{
    xr_vector<DeferredBoxSend>     deferred_box_sends;
    xr_vector<DeferredTraderReady> deferred_trader_ready;
};
static XrrPerLevel<HostContainerSyncLevelState> s_host_level;

void xrr_schedule_deferred_box_send(HSteamNetConnection peer_conn, u16 box_id, u8 kind, bool poll,
                                    u32 pending_new)
{
    const bool corpse = kind == 1;

    // For an already-stocked box, non-empty proves nothing: wait for the count to
    // grow past the pre-creation baseline.
    u32 min_items = 1;
    if (poll && pending_new && g_pGameLevel)
    {
        CObject* obj = Level().Objects.net_Find(box_id);
        if (CInventoryBox* box = obj ? smart_cast<CInventoryBox*>(obj) : nullptr)
            min_items = static_cast<u32>(box->m_items.size()) + pending_new;
    }
    s_host_level->deferred_box_sends.push_back({peer_conn, box_id, Device.dwTimeGlobal + BOX_SEND_DEADLINE_MS,
                                                Device.dwTimeGlobal + (corpse ? CORPSE_SEND_DELAY_MS : 0),
                                                Device.dwFrame + (corpse ? 0 : BOX_SETTLE_FRAMES),
                                                min_items, kind, poll});
}

void xrr_tick_deferred_box_send()
{
    if (s_host_level->deferred_box_sends.empty()) return;
    const u32 now = Device.dwTimeGlobal;

    xr_vector<DeferredBoxSend>& sends = s_host_level->deferred_box_sends;
    for (auto it = sends.begin(); it != sends.end(); )
    {
        // A fill of more than one drain tick's roots is still going out as rows.
        bool ready = now >= it->deadline;
        if (!ready && now >= it->earliest && Device.dwFrame >= it->earliest_frame
            && !xrr_has_pending_creations(it->box_id))
        {
            ready = !it->poll;
            if (it->poll && g_pGameLevel)
            {
                CObject* obj = Level().Objects.net_Find(it->box_id);
                CInventoryBox* box = obj ? smart_cast<CInventoryBox*>(obj) : nullptr;
                ready = box && static_cast<u32>(box->m_items.size()) >= it->min_items;
            }
        }
        if (ready)
        {
            xrr_send_container_ready(it->conn,
                                     it->kind == 1 ? XrrSnapKind::Corpse : XrrSnapKind::Box,
                                     it->box_id);
            it = sends.erase(it);
        }
        else
            ++it;
    }
}

// Deferred item property queue

// For an item whose holder comes up later; outlasts join stalls.
static constexpr u32 HOLDER_ONLINE_PROPS_DEADLINE_MS = 120000;

void xrr_defer_item_props(u16 item_id, XrrItemSnapshot snap, u16 container_id,
                          u32 deadline_ms)
{
    // The se_object blob must reach the CSE before the object comes online and its
    // binder runs; the deferred apply_to touches engine state only.
    snap.apply_se_data_to_cse(item_id);

    PendingItemProps props;
    props.item_id      = item_id;
    props.container_id = container_id;
    props.deadline     = Device.dwTimeGlobal + deadline_ms;
    props.snap         = std::move(snap);

    // Peer: one entry per id, or an update lands on an older copy that the newer one
    // then overwrites. The later deadline stays: a holder still awaiting its online
    // needs the long one.
    xr_vector<PendingItemProps>& pending = s_level->pending_props;
    if (xrr_peer())
    {
        const auto it = std::find_if(pending.begin(), pending.end(),
                                     [item_id](const PendingItemProps& entry) { return entry.item_id == item_id; });
        if (it != pending.end())
        {
            props.deadline = std::max(props.deadline, it->deadline);
            *it = std::move(props);
            return;
        }
    }
    pending.push_back(std::move(props));
}

bool xrr_defer_child_props(u16 item_id, const XrrItemSnapshot& snap, u16 holder, bool holder_live)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (mgr && mgr->mirrors().awaiting_online(holder))
        xrr_defer_item_props(item_id, snap, holder, HOLDER_ONLINE_PROPS_DEADLINE_MS);
    else if (holder_live)
        xrr_defer_item_props(item_id, snap);
    else
    {
        // The item may predate this fact. An older deferral would replay pre-fact
        // state if the holder came back online.
        CSE_Abstract* se = xrr_server_entity(item_id);
        const CSE_ALifeObject* ao = smart_cast<CSE_ALifeObject*>(se);
        if (se && !(ao && ao->m_bOnline))
            snap.bake_into_cse(se);
        snap.apply_se_data_to_cse(item_id);
        xr_vector<PendingItemProps>& pending = s_level->pending_props;
        pending.erase(
            std::remove_if(pending.begin(), pending.end(),
                           [item_id](const PendingItemProps& entry) { return entry.item_id == item_id; }),
            pending.end());
        return false;
    }
    return true;
}

void xrr_merge_pending_item_props(u16 item_id, u16 field_mask, const PeerInventoryItem& diff)
{
    // Every entry: the drain applies them in order, so an unmerged later one would win.
    for (PendingItemProps& props : s_level->pending_props)
        if (props.item_id == item_id)
            xrr_merge_inv_fields(field_mask, diff, props.snap);
}

void xrr_tick_pending_item_props()
{
    xr_vector<PendingItemProps>& pending = s_level->pending_props;
    if (pending.empty()) return;
    const u32 now = Device.dwTimeGlobal;

    auto write = pending.begin();
    for (auto read = pending.begin(); read != pending.end(); ++read)
    {
        CObject* obj = xrr_live_object(read->item_id);
        if (!obj)
        {
            // Every defer follows its CSE, so a missing one is a release: nothing
            // will come online.
            if (!xrr_server_entity(read->item_id))
                continue;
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

        // The refresh scheduled at spawn time can fire before the item is online.
        if (read->container_id != u16(-1))
            xrr_schedule_container_refresh(read->container_id);
    }
    pending.erase(write, pending.end());
}

// The CSE, not getDestroy() or m_items: a taken item is transferred, not
// destroyed, and m_items lags a frame behind the ID_Parent rewrite.
static bool cse_child_of(u16 item_id, u16 cont_id)
{
    // The engine NPC bolt has no alife-registry entry but a real, parented CSE.
    CSE_Abstract* se = xrr_server_entity(item_id);
    return se && se->ID_Parent == cont_id;
}

// CONTAINER_READY (peer-side)

void xrr_receive_container_ready(XrrDown& down)
{
    if (!g_pGameLevel) return;
    lua_State* L = down.L;
    XrrReader& rd = down.rd;

    const u8  kind_b = rd.r_u8();
    const u8  flags  = rd.r_u8();
    const u32 id32   = rd.r_u32();
    if (!rd.good() || kind_b > static_cast<u8>(XrrSnapKind::Npc))
        return;
    const auto kind  = static_cast<XrrSnapKind>(kind_b);
    const u32  money = kind != XrrSnapKind::Box ? rd.r_u32() : 0;
    const XrrStrView cfg = kind == XrrSnapKind::Npc ? rd.r_str() : XrrStrView{};
    if (!rd.good()) return;

    const u16 id = static_cast<u16>(id32);
    Msg("[xrRazom] container_ready: kind=%u id=%u flags=0x%02X money=%u",
        kind_b, id32, flags, money);

    switch (kind)
    {
    case XrrSnapKind::Box:
        // An empty treasure lost a materialisation race: once the request's own latch
        // runs out, it stays re-requestable.
        if (flags & XRR_READY_NONEMPTY)
        {
            xrr_mark_container_synced(id);
            if (flags & XRR_READY_TREASURE)
            {
                lua_pushnumber(L, id32);
                xrr_lua_call_safe(L, "xrr_on_treasure_box_received", 1);
            }
        }
        xrr_schedule_container_refresh(id);
        break;
    case XrrSnapKind::Corpse:
        if (CInventoryOwner* owner = smart_cast<CInventoryOwner*>(Level().Objects.net_Find(id)))
            if (owner->get_money() != money)
                owner->set_money(money, false);
        xrr_mark_container_synced(id);
        xrr_schedule_container_refresh(id);
        break;
    case XrrSnapKind::Npc:
        xrr_trader_ready_arrived(id, money, cfg.ptr, cfg.len);
        break;
    }
}

// Deferred trader reply (host-side)
static constexpr u32 TRADER_READY_DEADLINE_MS = 3000;

void xrr_schedule_trader_ready(u16 npc_id, HSteamNetConnection requester)
{
    xr_vector<DeferredTraderReady>& pending = s_host_level->deferred_trader_ready;
    for (const auto& entry : pending)
        if (entry.npc_id == npc_id && entry.requester == requester) return;
    pending.push_back({npc_id, requester, Device.dwTimeGlobal + TRADER_READY_DEADLINE_MS});
}

// A destroyed item stays in m_all until the client drains its event, and a
// created one reaches it frames after its fact, so both directions are checked.
bool xrr_npc_inventory_converged(u16 npc_id, u16* offender)
{
    if (offender) *offender = u16(-1);
    if (xrr_has_pending_creations(npc_id)) return false;

    CObject* obj = g_pGameLevel ? Level().Objects.net_Find(npc_id) : nullptr;
    CInventoryOwner* owner = obj ? smart_cast<CInventoryOwner*>(obj) : nullptr;
    CSE_Abstract* npc_se = xrr_server_entity(npc_id);
    if (!owner || !npc_se) return true;

    const auto differs = [offender](u16 item_id)
    {
        if (offender) *offender = item_id;
        return false;
    };

    const TIItemContainer& all = owner->inventory().m_all;
    for (PIItem item : all)
        if (item && !cse_child_of(item->object().ID(), npc_id))
            return differs(item->object().ID());

    for (u16 child_id : npc_se->children)
    {
        if (!smart_cast<CSE_ALifeItem*>(xrr_server_entity(child_id))) continue;
        CObject* child = Level().Objects.net_Find(child_id);
        CInventoryItem* itm = child ? smart_cast<CInventoryItem*>(child) : nullptr;
        if (!itm || std::find(all.begin(), all.end(), itm) == all.end())
            return differs(child_id);
    }
    return true;
}

// The reply then goes out over an inventory that still disagrees, so the line
// names what disagrees.
static void log_unconverged_at_deadline(u16 npc_id, u16 offender)
{
    CSE_Abstract* se = offender != u16(-1) ? xrr_server_entity(offender) : nullptr;
    const bool in_children = se && se->ID_Parent == npc_id;
    Msg("![xrRazom] container_open: npc=%u not converged at the deadline — item=%d sec=%s (%s)",
        npc_id, offender == u16(-1) ? -1 : int(offender),
        se ? se->s_name.c_str() : "<no-cse>",
        offender == u16(-1) ? "creation still queued"
            : in_children   ? "server child missing from the client inventory"
                            : "client item that is no server child");
}

void xrr_tick_deferred_trader_ready(XrrHost& host)
{
    xr_vector<DeferredTraderReady>& pending = s_host_level->deferred_trader_ready;
    if (pending.empty()) return;
    if (!g_pGameLevel) return;
    const u32 now = Device.dwTimeGlobal;

    for (auto it = pending.begin(); it != pending.end(); )
    {
        CObject* obj = Level().Objects.net_Find(it->npc_id);
        CInventoryOwner* owner = obj ? smart_cast<CInventoryOwner*>(obj) : nullptr;

        // The requester's trade UI waits on this reply, so only a vanished NPC or a
        // gone peer drops it; an empty or dead NPC still answers.
        if (!owner || !host.net.get_player_manager()->netid_by_conn(it->requester))
        {
            it = pending.erase(it);
            continue;
        }
        u16 offender = u16(-1);
        if (!xrr_npc_inventory_converged(it->npc_id, &offender))
        {
            if (now < it->deadline) { ++it; continue; }
            log_unconverged_at_deadline(it->npc_id, offender);
        }
        xrr_send_container_ready(it->requester, XrrSnapKind::Npc, it->npc_id);
        it = pending.erase(it);
    }
}

// Synced-container tracking (peer-side)
// A TTL, not a latch: the open-time request is what runs the host's loot and
// restock work again.
static constexpr u32 CONTAINER_SYNC_TTL_MS = 5000;

struct PeerContainerSyncLevelState
{
    xr_map<u16, u32> synced_containers;   // wire id → reply time
    u16              open_partner = u16(-1);
};
static XrrPerLevel<PeerContainerSyncLevelState> s_peer_level;

void xrr_mark_container_synced(u16 box_id)    { s_peer_level->synced_containers[box_id] = Device.dwTimeGlobal; }
bool xrr_is_container_synced(u16 box_id)
{
    xr_map<u16, u32>& synced = s_peer_level->synced_containers;
    auto it = synced.find(box_id);
    if (it == synced.end()) return false;
    if (Device.dwTimeGlobal - it->second < CONTAINER_SYNC_TTL_MS) return true;
    synced.erase(it);
    return false;
}

void xrr_note_open_partner(u16 id) { s_peer_level->open_partner = id; }

void xrr_refresh_open_partner_on_arrival(u16 item_id)
{
    const u16 partner = s_peer_level->open_partner;
    if (partner == u16(-1)) return;
    // The CSE parent: the client ownership lands after net_Spawn.
    const CSE_Abstract* se = xrr_server_entity(item_id);
    if (se && se->ID_Parent == partner)
        xrr_schedule_container_refresh(partner);
}

// kind: 0 = box, 1 = corpse.
static void peer_request_container_contents(XrrPeer& peer, u16 id, u8 kind)
{
    xrr_note_open_partner(id);

    if (xrr_is_container_synced(id))
    {
        Msg("[xrRazom] request_container_contents: BLOCKED by synced flag id=%u kind=%u",
            id, kind);
        return;
    }

    XrrWriter writer;
    writer.w_u8(kind);
    writer.w_u32(id);
    peer.net.send_to_host_reliable(XrrMsgType::CONTAINER_OPEN, writer.buf);

    // At request time too: one open can arrive through both StartCarBody and
    // xrr_on_object_use.
    xrr_mark_container_synced(id);
}

static void peer_request_container_open(XrrPeer& peer, u16 container_id, bool is_corpse)
{
    if (is_corpse)
    {
        CObject* obj = g_pGameLevel ? Level().Objects.net_Find(container_id) : nullptr;
        CEntityAlive* ea = obj ? smart_cast<CEntityAlive*>(obj) : nullptr;
        Msg("[xrRazom] StartCarBody(corpse): other_id=%u alive=%d",
            container_id, ea ? (ea->g_Alive() ? 1 : 0) : -1);
    }

    peer_request_container_contents(peer, container_id, is_corpse ? 1 : 0);
}

// Self-gating, so the UI caller carries no session logic.
void xrr_request_container_open(u16 container_id, bool is_corpse)
{
    if (XrrPeer* peer = xrr_peer())
        peer_request_container_open(*peer, container_id, is_corpse);
}

void xrr_on_object_use(CGameObject* target, CGameObject* who_use)
{
    XrrPeer* peer = xrr_peer();
    if (!peer) return;
    if (!target || !who_use || who_use != Actor()) return;

    bool is_corpse;
    if (target->cast_inventory_box())
        is_corpse = false;
    else if (target->cast_stalker() && !target->cast_entity_alive()->g_Alive())
        is_corpse = true;
    else
        return;

    Msg("[xrRazom] object use -> container request id=%u kind=%u", target->ID(), is_corpse ? 1 : 0);
    peer_request_container_open(*peer, target->ID(), is_corpse);
}

static xr_string trader_cfg_of(XrrHost& host, u16 id)
{
    xr_string cfg;
    lua_State* L = host.net.lua_state();
    if (!L) return cfg;
    lua_getglobal(L, "xrr_get_trader_cfg");
    if (!lua_isfunction(L, -1))
    {
        lua_pop(L, 1);
        return cfg;
    }
    lua_pushnumber(L, id);
    if (xrr_lua_pcall(L, 1, 1, "xrr_get_trader_cfg"))
    {
        if (lua_isstring(L, -1))
            cfg = lua_tostring(L, -1);
        lua_pop(L, 1);
    }
    return cfg;
}

static void host_send_container_ready(XrrHost& host, HSteamNetConnection peer_conn,
                                      XrrSnapKind kind, u16 id)
{
    CObject* obj = Level().Objects.net_Find(id);
    XrrWriter writer;
    writer.w_u8(static_cast<u8>(kind));
    const size_t flags_pos = writer.buf.size();
    writer.w_u8(0);
    writer.w_u32(id);

    // Parts are minted only for the peer's look, here: the open's own items are
    // online by now and their condition has settled. Each mint voices its SE_DATA.
    u8  flags = 0;
    u32 items = 0;
    if (kind == XrrSnapKind::Box)
    {
        if (CInventoryBox* box = obj ? smart_cast<CInventoryBox*>(obj) : nullptr)
        {
            for (u16 item_id : box->m_items)
            {
                xrr_mint_parts_on_look(item_id);
                CObject* itm = Level().Objects.net_Find(item_id);
                if (itm && smart_cast<CInventoryItem*>(itm)) ++items;
            }
        }
        else if (const CSE_ALifeInventoryBox* box_se = obj ? nullptr
                     : smart_cast<CSE_ALifeInventoryBox*>(xrr_server_entity(id)))
            // Offline here: the parts blob already on each child is what the peer has.
            items = static_cast<u32>(box_se->children.size());
        else
        {
            Msg("![xrRazom] send_container_ready: not a box id=%u", id);
            return;
        }
        if (items) flags |= XRR_READY_NONEMPTY;
        if (xrr_lua_call_bool(ai().script_engine().lua(), "xrr_is_treasure_box", id))
            flags |= XRR_READY_TREASURE;
    }
    else
    {
        CInventoryOwner* owner = obj ? smart_cast<CInventoryOwner*>(obj) : nullptr;
        if (!owner)
        {
            Msg("![xrRazom] send_container_ready: not an inventory owner id=%u", id);
            return;
        }
        // Trade stock is the ruck: the equipped weapon belongs to the mirror-weapon stream.
        const TIItemContainer& list = kind == XrrSnapKind::Npc ? owner->inventory().m_ruck
                                                               : owner->inventory().m_all;
        for (PIItem item : list)
        {
            if (!item || item->IsInvalid()) continue;
            xrr_mint_parts_on_look(item->object().ID());
            ++items;
        }
        writer.w_u32(static_cast<u32>(owner->get_money()));
        if (kind == XrrSnapKind::Npc)
            writer.w_str(trader_cfg_of(host, id).c_str());
    }
    writer.buf[flags_pos] = flags;
    host.net.send_rpc_to_conn(peer_conn, XrrMsgType::CONTAINER_READY, writer.buf);

    Msg("[xrRazom] send_container_ready: id=%u kind=%u flags=0x%02X items=%u",
        id, static_cast<u8>(kind), flags, items);
}

void xrr_send_container_ready(HSteamNetConnection peer_conn, XrrSnapKind kind, u16 id)
{
    if (!g_pGameLevel) return;
    if (XrrHost* host = xrr_host())
        host_send_container_ready(*host, peer_conn, kind, id);
}

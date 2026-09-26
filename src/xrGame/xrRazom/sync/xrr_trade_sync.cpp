#include "stdafx.h"
#include "pch_script.h"
#include "xrr_trade_sync.h"
#include "xrr_item_snapshot.h"
#include "xrr_npc_lock.h"
#include "xrr_container_sync.h"
#include "xrr_container_intent.h"
#include "../ai/xrr_ai_broadcast.h"
#include "../net/xrr_net_manager.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_lua_call.h"
#include "Level.h"
#include "../../xrEngine/xr_object_list.h"
#include "Inventory_item.h"
#include "InventoryOwner.h"
#include "GameObject.h"
#include "ai_space.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "ai_object_location.h"
#include "UIGameSP.h"
#include "ui/UIActorMenu.h"
#include "Actor.h"
#include "ActorCondition.h"
#include "script_engine.h"
#include "xrr_possession.h"
#include "xrr_mirror_map.h"
#include "xrr_entity_release.h"
#include "xrServer_Objects_ALife.h"
#include <unordered_map>

// Open-pending flag
static bool s_trade_open_pending = false;
static u16  s_stock_pending_npc  = u16(-1);

// A TTL, not a latch: the peer's stock solicit is what triggers the host's lazy
// restock check, so a permanent latch would leave the trader stale forever.
static constexpr u32 TRADER_SYNC_TTL_MS = 5000;
static xr_map<u32, u32> s_synced_traders;   // host_id → stock-apply time

static u32 s_stock_request_sent_ms = 0;
static constexpr u32 STOCK_REQUEST_RETRY_MS = 5000;

// A second reconcile inside this window cannot see the first one's spawns yet
// (alife create lags CInventory by frames) and would spawn the whole stock again.
static xr_map<u32, u32> s_last_stock_reconcile;
static constexpr u32 STOCK_RECONCILE_COOLDOWN_MS = 3000;

void xrr_trade_set_open_pending(bool v)  { s_trade_open_pending = v; }
bool xrr_trade_is_open_pending()         { return s_trade_open_pending; }
u16  xrr_trade_stock_pending_npc()       { return s_stock_pending_npc; }
void xrr_trade_clear_stock_pending()     { s_stock_pending_npc = u16(-1); }
bool xrr_trade_is_synced(u32 host_id)
{
    auto it = s_synced_traders.find(host_id);
    if (it == s_synced_traders.end()) return false;
    if (Device.dwTimeGlobal - it->second < TRADER_SYNC_TTL_MS) return true;
    s_synced_traders.erase(it);
    return false;
}

// Deferred trade UI open

// The open waits until every spawned id is parented to the trader; this caps a
// spawn that never lands.
static constexpr u32 TRADE_OPEN_TIMEOUT_MS = 2000;
static u16            s_pending_trade_npc    = u16(-1);
static u32            s_pending_trade_time   = 0;
static xr_vector<u16> s_pending_trade_spawns;

// Handoff from the last reconcile to the open scheduled right after it.
static u16            s_last_reconcile_npc = u16(-1);
static xr_vector<u16> s_last_reconcile_spawns;

u16 xrr_trade_deferred_open_npc() { return s_pending_trade_npc; }

void xrr_schedule_trade_open(u16 local_npc_id)
{
    s_pending_trade_npc  = local_npc_id;
    s_pending_trade_time = Device.dwTimeGlobal + TRADE_OPEN_TIMEOUT_MS;
    s_pending_trade_spawns.clear();
    if (s_last_reconcile_npc == local_npc_id)
        s_pending_trade_spawns = s_last_reconcile_spawns;
    // A stale list must not gate a later open on a recycled id.
    s_last_reconcile_npc = u16(-1);
    s_last_reconcile_spawns.clear();
}

void xrr_tick_trade_open()
{
    if (s_pending_trade_npc == u16(-1)) return;

    if (Device.dwTimeGlobal < s_pending_trade_time)
    {
        for (u16 id : s_pending_trade_spawns)
        {
            CObject* o = g_pGameLevel ? Level().Objects.net_Find(id) : nullptr;
            if (!o || o->getDestroy() || !o->H_Parent()
                || o->H_Parent()->ID() != s_pending_trade_npc)
                return;
        }
    }
    else
    {
        for (u16 id : s_pending_trade_spawns)
        {
            CObject* o = g_pGameLevel ? Level().Objects.net_Find(id) : nullptr;
            if (!o || o->getDestroy() || !o->H_Parent()
                || o->H_Parent()->ID() != s_pending_trade_npc)
                Msg("![xrRazom] trade_open: id=%u still not in trader %u at timeout — opening anyway",
                    id, s_pending_trade_npc);
        }
    }

    u16 npc_id = s_pending_trade_npc;
    s_pending_trade_npc = u16(-1);
    s_pending_trade_spawns.clear();

    if (!g_pGameLevel) return;

    CObject* obj = Level().Objects.net_Find(npc_id);
    if (!obj) return;

    CInventoryOwner* npc_owner = smart_cast<CInventoryOwner*>(obj);
    if (!npc_owner) return;

    CActor* actor = smart_cast<CActor*>(Level().CurrentEntity());
    if (!actor) return;

    CInventoryOwner* actor_owner = smart_cast<CInventoryOwner*>(actor);
    if (!actor_owner) return;

    CUIGameSP* game_sp = smart_cast<CUIGameSP*>(CurrentGameUI());
    if (!game_sp) return;

    Msg("[xrRazom] xrr_tick_trade_open: opening trade UI for npc=%u", npc_id);
    s_trade_open_pending = true;
    game_sp->StartTrade(actor_owner, npc_owner);
    s_trade_open_pending = false;
}

// The server parent, not the inventory: Process_event_reject rewrites ID_Parent
// inline, while CInventory::DropItem erases m_all only when the event drains.
static bool cse_child_of(u16 item_id, u16 owner_id)
{
    CSE_Abstract* se = xrr_server_entity(item_id);
    return se && se->ID_Parent == owner_id;
}

// Peer: Npc-kind snapshot application

// Empty cfg = the host trader has no profile; the mirror keeps its local fallback.
static void apply_trader_profile(u16 local_id, const char* cfg, size_t len)
{
    if (!cfg || len == 0) return;
    XrrNetManager* mgr = XrrNetManager::get();
    lua_State* L = mgr ? mgr->lua_state() : nullptr;
    if (!L) return;
    lua_pushnumber(L, local_id);
    lua_pushlstring(L, cfg, len);
    xrr_lua_call_safe(L, "xrr_apply_trader_profile", 2);
}

void xrr_apply_npc_snapshot(u16 local_id, u32 host_id,
                            xr_vector<XrrItemSnapshot>& items,
                            u32 money, const char* cfg, size_t cfg_len,
                            bool stock)
{
    apply_trader_profile(local_id, cfg, cfg_len);

    if (stock)
        s_last_stock_reconcile[host_id] = Device.dwTimeGlobal;
    s_last_reconcile_npc = local_id;
    s_last_reconcile_spawns.clear();
    xrr_reconcile_set(XrrSnapKind::Npc, local_id, items, money,
                      &s_last_reconcile_spawns);

    // The mirror's weapon arm waits on this snapshot.
    if (XrrNetManager* mgr = XrrNetManager::get())
        mgr->mirrors().rearm(local_id);

    // A join apply must not latch: it would suppress the first-open solicit that
    // makes this peer a restock recipient.
    if (stock)
        s_synced_traders[host_id] = Device.dwTimeGlobal;
}

void xrr_npc_snapshot_arrived(u32 host_id,
                              xr_vector<XrrItemSnapshot>&& items,
                              u32 money, const char* cfg, size_t cfg_len,
                              bool corrective, bool stock)
{
    if (!g_pGameLevel) return;
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr) return;

    const u16 total = static_cast<u16>(items.size());

    // Never inline: the drain stamps the settle window the mirror weapon arm
    // waits on; skipping it mints a duplicate weapon.
    if (!stock)
    {
        mgr->queue_npc_inventory(host_id, std::move(items), money,
                                 cfg ? xr_string(cfg, cfg_len) : xr_string(),
                                 /*stock=*/false);
        return;
    }

    const bool open_ui = (s_stock_pending_npc == static_cast<u16>(host_id));
    if (open_ui) xrr_trade_clear_stock_pending();

    // A static CAI_Trader is never mirror-registered but shares the host id too.
    const u16 local_id = static_cast<u16>(host_id);
    CObject*  obj      = mgr->is_host() ? nullptr : mgr->mirrors().resolve_obj(local_id);
    // id 0 is THIS machine's own actor.
    if (!obj && local_id != 0)
    {
        CObject* o = Level().Objects.net_Find(local_id);
        if (o && smart_cast<CInventoryOwner*>(o))
            obj = o;
    }

    if (!obj)
    {
        mgr->queue_npc_inventory(host_id, std::move(items), money,
                                 cfg ? xr_string(cfg, cfg_len) : xr_string(),
                                 /*stock=*/true);
        Msg("[xrRazom] npc_snapshot: npc %u not found, stock queued (%u items)", host_id, total);
        return;
    }

    if (!smart_cast<CInventoryOwner*>(obj))
    {
        Msg("![xrRazom] npc_snapshot: not CInventoryOwner id=%u", local_id);
        return;
    }

    // A corrective send means our mirror is known wrong, so it bypasses the cooldown.
    auto lit = s_last_stock_reconcile.find(host_id);
    const bool reconcile_on_cooldown =
        !corrective &&
        lit != s_last_stock_reconcile.end() &&
        Device.dwTimeGlobal - lit->second < STOCK_RECONCILE_COOLDOWN_MS;

    if (reconcile_on_cooldown)
    {
        apply_trader_profile(local_id, cfg, cfg_len);
        if (CInventoryOwner* owner = smart_cast<CInventoryOwner*>(obj))
            owner->set_money(money, false);
        s_synced_traders[host_id] = Device.dwTimeGlobal;
        Msg("[xrRazom] npc_snapshot: npc=%u duplicate response, reconcile skipped", local_id);
    }
    else
        xrr_apply_npc_snapshot(local_id, host_id, items, money, cfg, cfg_len,
                               /*stock=*/true);

    if (open_ui)
        xrr_schedule_trade_open(local_id);

    Msg("[xrRazom] npc_snapshot: npc=%u items=%u money=%u open_ui=%d",
        local_id, total, money, open_ui ? 1 : 0);
}

// Host: process peer buy

void xrr_host_process_buy(u32 npc_host_id, const XrrItemSnapshot& snap,
                          HSteamNetConnection buyer, u16 buyer_avatar_id)
{
    if (!g_pGameLevel) return;

    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host()) return;

    const u16 npc_id = static_cast<u16>(npc_host_id);
    CObject* obj = Level().Objects.net_Find(npc_id);
    if (!obj) return;

    CInventoryOwner* owner = smart_cast<CInventoryOwner*>(obj);
    if (!owner) return;

    const bool can_move = buyer_avatar_id != u16(-1);

    XrrItemResolve cause = XrrItemResolve::Resolved;
    const u16 id = xrr_held_item_by_id(npc_id, snap.item_id, snap.section.c_str(),
                                       "trade-buy", /*report_contention=*/true, &cause);
    if (id != u16(-1))
    {
        // The buyer predicted nothing, so a failure refuses rather than destroys.
        if (can_move && xrr_transfer_item(id, buyer_avatar_id, nullptr, nullptr))
            return;
        Msg("![xrRazom][possess] trade-buy: %s(%u) -> avatar %u REFUSED (%s) — "
            "nothing moved anywhere", snap.section.c_str(), id, buyer_avatar_id,
            can_move ? "transfer failed" : "avatar not materialised");
        return;
    }

    // The mover's facts or the restock resync converge the buyer.
    if (cause == XrrItemResolve::Contended)
    {
        Msg("[xrRazom][possess] trade-buy: id %u (%s) already moved out of npc %u — "
            "contention, no corrective", snap.item_id, snap.section.c_str(), npc_id);
        return;
    }

    Msg("![xrRazom][possess] trade-buy: id %u (%s) unresolved in npc %u — "
        "divergence, corrective send",
        snap.item_id, snap.section.c_str(), npc_id);
    xrr_send_container_snapshot(buyer, XrrSnapKind::Npc, npc_id, XRR_SNAP_CORRECTIVE);
}

// Host: process peer sell

void xrr_host_process_sell(u32 npc_host_id, const XrrItemSnapshot& snap,
                           HSteamNetConnection seller, u16 seller_avatar_id)
{
    if (!g_pGameLevel) return;

    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host()) return;

    const u16 npc_id = static_cast<u16>(npc_host_id);
    CObject* obj = Level().Objects.net_Find(npc_id);
    if (!obj) return;

    CGameObject* go = smart_cast<CGameObject*>(obj);
    if (!go) return;

    Fvector pos  = obj->Position();
    u32     lvid = go->ai_location().level_vertex_id();
    u16     gvid = go->ai_location().game_vertex_id();

    // Gates only the transfer arm: promotion needs no avatar.
    const bool can_move = seller_avatar_id != u16(-1);

    if (snap.item_id != u16(-1))
    {
        if (can_move && xrr_avatar_holds_item(seller_avatar_id, snap.item_id, snap.section.c_str()))
        {
            if (xrr_transfer_item(snap.item_id, npc_id, nullptr, &snap,
                                  u32(-1), u16(-1), static_cast<u32>(seller)))
                return;
            Msg("![xrRazom][possess] trade-sell: %s(%u) avatar %u -> npc %u FAILED — "
                "nothing moved anywhere", snap.section.c_str(), snap.item_id,
                seller_avatar_id, npc_id);
            return;
        }
        else
        {
            if (xrr_retire_phantom_intent(snap.item_id, snap.section.c_str(),
                                          static_cast<u32>(seller), "trade-sell"))
                return;
            // No entity behind the id: the peer minted this item itself. Other
            // peers converge at their next solicited stock; NPC_LOCK keeps them out.
            CSE_Abstract* pse = xrr_promote_leased_id(snap.item_id, snap, pos, lvid, gvid, npc_id);
            if (pse)
                xrr_defer_item_props(pse->ID, snap);
        }
        return;
    }

    Msg("![xrRazom][possess] trade-sell: %s named no id — refused, nothing spawned",
        snap.section.c_str());
}

// Trade transfer suppression

static xr_map<u16, u32> s_trade_suppressed_items;  // item_id → timestamp
static constexpr u32 TRADE_SUPPRESS_TTL_MS = 2000;

bool xrr_is_trade_transfer(u16 item_id)
{
    auto it = s_trade_suppressed_items.find(item_id);
    if (it == s_trade_suppressed_items.end()) return false;
    if (Device.dwTimeGlobal - it->second < TRADE_SUPPRESS_TTL_MS)
        return true;
    s_trade_suppressed_items.erase(it);
    return false;
}

// Trade transfer notification

void xrr_notify_trade_transfer(u16 from_id, u16 to_id, u16 item_id)
{
    if (!g_pGameLevel) return;
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active()) return;

    CObject* from_obj = Level().Objects.net_Find(from_id);
    CObject* to_obj   = Level().Objects.net_Find(to_id);
    CObject* item_obj = Level().Objects.net_Find(item_id);
    if (!from_obj || !to_obj || !item_obj) return;

    CActor* actor_from = smart_cast<CActor*>(from_obj);
    CActor* actor_to   = smart_cast<CActor*>(to_obj);

    CInventoryOwner* npc_owner = nullptr;
    u16 npc_id = 0;
    bool item_removed_from_npc = false;

    if (actor_from && !actor_to)
    {
        CEntityAlive* ea = smart_cast<CEntityAlive*>(to_obj);
        if (!ea || !ea->g_Alive()) return;
        npc_owner = smart_cast<CInventoryOwner*>(to_obj);
        npc_id = to_id;
        item_removed_from_npc = false;
    }
    else if (!actor_from && actor_to)
    {
        CEntityAlive* ea = smart_cast<CEntityAlive*>(from_obj);
        if (!ea || !ea->g_Alive()) return;
        npc_owner = smart_cast<CInventoryOwner*>(from_obj);
        npc_id = from_id;
        item_removed_from_npc = true;
    }
    else
    {
        return;
    }

    if (!npc_owner) return;

    CInventoryItem* itm = smart_cast<CInventoryItem*>(item_obj);
    if (!itm) return;

    s_trade_suppressed_items[item_id] = Device.dwTimeGlobal;

    const u32 npc_host_id = npc_id;

    // The host's own trade is stated by the ownership seam as ITEM_MOVE.
    if (!mgr->is_host())
    {
        if (item_removed_from_npc)
            xrr_send_trader_buy(npc_host_id, XrrItemSnapshot::matcher_of(itm));
        else
            xrr_send_trader_sell(npc_host_id, XrrItemSnapshot::from_item(itm));
    }
}

// Host: restock resync

// CPurchaseList::process destroys the trader's ruck before spawning the new
// stock, so peers get a full corrective resync rather than add-deltas.
static xr_map<u16, xr_set<u32>> s_stock_recipients;   // npc_id → connections

struct PendingRestock
{
    u16 npc_id;
    u32 deadline;
};

static xr_vector<PendingRestock> s_pending_restocks;
// buy_supplies' spawns and DestroyObject()s both reach CInventory frames later.
static constexpr u32 RESTOCK_RESYNC_DELAY_MS = 800;

static xr_map<u16, HSteamNetConnection> s_deferred_stock_requests;

void xrr_trade_note_stock_recipient(u16 npc_id, HSteamNetConnection peer)
{
    if (peer == k_HSteamNetConnection_Invalid) return;
    s_stock_recipients[npc_id].insert(static_cast<u32>(peer));
}

bool xrr_host_restock_pending(u16 npc_id)
{
    for (size_t i = 0; i < s_pending_restocks.size(); ++i)
        if (s_pending_restocks[i].npc_id == npc_id) return true;
    return false;
}

void xrr_host_defer_stock_send(u16 npc_id, HSteamNetConnection requester)
{
    s_deferred_stock_requests[npc_id] = requester;
}

// True when a request is in flight; the caller defers the trade UI, and the stock
// response reopens it.
bool xrr_trade_request_stock_if_needed(u16 npc_local_id)
{
    if (xrr_trade_is_open_pending()) return false;   // response-driven reopen in flight

    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active() || mgr->is_host()) return false;

    const u32 host_id = npc_local_id;
    if (xrr_trade_is_synced(host_id)) return false;

    // Trade-button spam must not send duplicates: crossing responses double-spawn the stock.
    if (s_stock_pending_npc == npc_local_id &&
        Device.dwTimeGlobal - s_stock_request_sent_ms < STOCK_REQUEST_RETRY_MS)
        return true;

    s_stock_pending_npc     = npc_local_id;
    s_stock_request_sent_ms = Device.dwTimeGlobal;
    xrr_request_trader_stock(npc_local_id);
    return true;
}

void xrr_trade_open_after_lock(u16 npc_local_id)
{
    if (xrr_trade_request_stock_if_needed(npc_local_id))
        return;                              // the stock response opens the window
    xrr_schedule_trade_open(npc_local_id);
}

void xrr_host_restock_schedule(u16 npc_id)
{
    if (!g_pGameLevel) return;
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host() || !mgr->is_session_active()) return;

    for (size_t i = 0; i < s_pending_restocks.size(); ++i)
        if (s_pending_restocks[i].npc_id == npc_id) return;

    PendingRestock pr;
    pr.npc_id   = npc_id;
    pr.deadline = Device.dwTimeGlobal + RESTOCK_RESYNC_DELAY_MS;
    s_pending_restocks.push_back(pr);
}

void xrr_tick_restock_diffs()
{
    if (s_pending_restocks.empty()) return;
    if (!g_pGameLevel) return;
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host()) return;

    u32 now = Device.dwTimeGlobal;

    for (size_t i = 0; i < s_pending_restocks.size(); )
    {
        if (now < s_pending_restocks[i].deadline) { ++i; continue; }

        u16 npc_id = s_pending_restocks[i].npc_id;
        s_pending_restocks.erase(s_pending_restocks.begin() + i);

        // A parked requester is flushed unconditionally so its trade UI never hangs.
        xr_set<u32> targets;
        auto rec = s_stock_recipients.find(npc_id);
        if (rec != s_stock_recipients.end())
            targets = rec->second;

        auto rq = s_deferred_stock_requests.find(npc_id);
        if (rq != s_deferred_stock_requests.end())
        {
            targets.insert(static_cast<u32>(rq->second));
            s_deferred_stock_requests.erase(rq);
        }

        if (targets.empty()) continue;

        // Corrective: must reconcile even inside the peer's reconcile cooldown.
        for (u32 conn : targets)
            xrr_send_container_snapshot(static_cast<HSteamNetConnection>(conn),
                                        XrrSnapKind::Npc, npc_id, XRR_SNAP_CORRECTIVE);

        Msg("[xrRazom] restock_resync: npc=%u -> %u peer(s)", npc_id,
            static_cast<u32>(targets.size()));
    }
}

void xrr_trade_forget_peer(HSteamNetConnection conn)
{
    const u32 c = static_cast<u32>(conn);
    for (auto it = s_stock_recipients.begin(); it != s_stock_recipients.end(); )
    {
        it->second.erase(c);
        it = it->second.empty() ? s_stock_recipients.erase(it) : std::next(it);
    }
    for (auto it = s_deferred_stock_requests.begin(); it != s_deferred_stock_requests.end(); )
        it = (it->second == conn) ? s_deferred_stock_requests.erase(it) : std::next(it);
}

// Outbound sends (peer → host)

void xrr_request_trader_stock(u16 local_npc_id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || mgr->is_host()) return;

    // Not the pending lock id: a lock can be re-pointed mid-request.
    const u32 host_id = static_cast<u32>(local_npc_id);

    Msg("[xrRazom] request_trader_stock: id=%u", host_id);

    XrrWriter w;
    w.w_u8(static_cast<u8>(XrrSnapKind::Npc));
    w.w_u32(host_id);
    mgr->send_to_host_reliable(XrrMsgType::CONTAINER_OPEN, w.buf);
}

void xrr_send_trader_buy(u32 npc_host_id, const XrrItemSnapshot& snap)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr) return;

    XrrWriter w;
    w.w_u8(XRR_INTENT_BUY);
    w.w_u32(npc_host_id);
    snap.write(w);
    mgr->send_to_host_reliable(XrrMsgType::ITEM_INTENT, w.buf);
}

void xrr_send_trader_sell(u32 npc_host_id, const XrrItemSnapshot& snap)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr) return;

    XrrWriter w;
    w.w_u8(XRR_INTENT_SELL);
    w.w_u32(npc_host_id);
    snap.write(w);
    mgr->send_to_host_reliable(XrrMsgType::ITEM_INTENT, w.buf);
}

// Cleanup

void xrr_trade_sync_clear()
{
    s_pending_trade_npc  = u16(-1);
    s_pending_trade_time = 0;
    s_trade_open_pending       = false;
    s_stock_pending_npc  = u16(-1);
    s_stock_request_sent_ms = 0;
    s_synced_traders.clear();
    s_last_stock_reconcile.clear();
    s_stock_recipients.clear();
    s_pending_restocks.clear();
    s_deferred_stock_requests.clear();
}

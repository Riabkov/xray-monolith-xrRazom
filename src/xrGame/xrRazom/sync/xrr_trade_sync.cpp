#include "stdafx.h"
#include "pch_script.h"
#include "xrr_trade_sync.h"
#include "xrr_item_snapshot.h"
#include "xrr_npc_lock.h"
#include "xrr_container_sync.h"
#include "../ai/xrr_ai_broadcast.h"   // XRR_BULK_CHUNK_BYTES
#include "../net/xrr_net_manager.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_lua_call.h"
#include "Level.h"
#include "../../xrEngine/xr_object_list.h"
#include "Inventory_item.h"
#include "InventoryOwner.h"
#include "Inventory.h"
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
#include "xrr_possession.h"          // xrr_transfer_item / promote / contention telemetry
#include "xrr_mirror_map.h"          // adopt-by-id + fallback record
#include "xrr_entity_release.h"      // xrr_server_entity (non-alife bolt resolve)
#include "xrServer_Objects_ALife.h"  // CSE_Abstract::ID_Parent
#include <algorithm>
#include <unordered_map>

// ── Open-pending flag ───────────────────────────────────────────────────────
static bool s_trade_open_pending = false;
// The NPC a stock request is in flight for — see the header for why this is an
// id and not a bool.
static u16  s_stock_pending_npc  = u16(-1);

// TTL debounce, not a permanent latch (same lesson as s_synced_containers):
// "synced" only suppresses re-solicits briefly after a stock apply. The peer's
// CONTAINER_OPEN solicit is what triggers the host's lazy restock check
// (xrr_prepare_trader_stock → trade_manager.update, self-gated on
// resupply_time) — a permanent latch suppressed it forever, so a trader whose
// resupply came due while only peers visited him stayed stale until the HOST
// opened his own trade UI.
static constexpr u32 TRADER_SYNC_TTL_MS = 5000;
static xr_map<u32, u32> s_synced_traders;   // host_id → stock-apply time

// Peer: when the last stock request (CONTAINER_OPEN kind=Npc) went out; gates
// re-requests while a response is in flight (see xrr_trade_request_stock_if_needed).
static u32 s_stock_request_sent_ms = 0;
static constexpr u32 STOCK_REQUEST_RETRY_MS = 5000;

// Peer: host_id → time of the last full-stock reconcile. A second
// stock snapshot inside this window is NOT reconciled: the first
// reconcile's spawns are still materializing (alife create lags CInventory by
// frames), so a re-reconcile can't see them and would spawn the whole stock
// again. Deltas keep the stock current; a genuine re-sync is never this close.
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

// ── Deferred trade UI open ──────────────────────────────────────────────────
// Readiness-gated, not timed: the stock reconcile's spawns are async (alife
// spawn → client object → ownership take), and a fixed delay opened the window
// before a churny reconcile finished materializing — items missing from the
// first trade window. Open as soon as every spawned id is parented to the
// trader; the hard cap covers a spawn that never lands.
static constexpr u32 TRADE_OPEN_TIMEOUT_MS = 2000;
static u16            s_pending_trade_npc    = u16(-1);
static u32            s_pending_trade_time   = 0;
static xr_vector<u16> s_pending_trade_spawns;

// Handoff from the reconcile xrr_apply_npc_snapshot just ran — consumed by
// xrr_schedule_trade_open when the ids match (the open is scheduled immediately
// after the apply in xrr_npc_snapshot_arrived).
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
    // Consume the handoff — a stale list must not gate a later open on a
    // recycled id.
    s_last_reconcile_npc = u16(-1);
    s_last_reconcile_spawns.clear();
}

void xrr_tick_trade_open()
{
    if (s_pending_trade_npc == u16(-1)) return;

    if (Device.dwTimeGlobal < s_pending_trade_time)
    {
        // Still waiting on the reconcile's spawns: an item is ready once its
        // client object is live and the trader owns it (ownership take done).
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

// Defensive slot teardown before destruction — shared by the single-item and
// bulk destroy paths. A freed-but-still-slotted weapon is a UAF for the AI
// best-weapon evaluator (ffGetTheBestWeapon -> ItemFromSlot ->
// GetSuitableAmmoTotal on freed memory); the manual container filters only
// scrub m_all/m_ruck/m_belt, never m_slots. DropItem is the engine's own slot
// teardown (nulls m_slots[CurrSlot()] + removes from m_all + m_pInventory).
static void drop_slot_before_destroy(CInventoryOwner* owner, CObject* obj)
{
    CInventoryItem* inv = smart_cast<CInventoryItem*>(obj);
    if (inv && inv->m_pInventory == &owner->inventory()
            && inv->CurrPlace() == eItemPlaceSlot   // DropItem switch needs this (NODEFAULT)
            && owner->inventory().InSlot(inv))
        owner->inventory().DropItem(&inv->object(), true, true);   // CGameObject*, not raw CObject*
}

// ── Single-item detach + destroy ────────────────────────────────────────────
// Removes one item from the owner's inventory containers + parent BEFORE
// queueing its (async) destruction. Without the synchronous detach the item
// lingers in m_all until the engine processes GE_DESTROY a frame later, so a
// second same-section delta/buy re-selects the same physical object and tears
// it down twice → orphan-path crash. Mirrors xrr_npc_detach_destroy_items
// (the unified reconcile's Npc release arm) for the single-item case.
static void detach_and_destroy_item(CInventoryOwner* owner, PIItem item)
{
    if (!item) return;
    CObject* obj  = &item->object();
    const u16 id  = obj->ID();

    // Never strip the active slot out from under the engine — clear it first.
    if (PIItem active = owner->inventory().ActiveItem())
        if (active->object().ID() == id)
            owner->inventory().SetActiveSlot(NO_ACTIVE_SLOT);

    drop_slot_before_destroy(owner, obj);

    auto filter = [id](TIItemContainer& c) {
        c.erase(std::remove_if(c.begin(), c.end(), [id](PIItem it) {
            return it && it->object().ID() == id;
        }), c.end());
    };
    filter(owner->inventory().m_all);
    filter(owner->inventory().m_ruck);
    filter(owner->inventory().m_belt);

    if (CInventoryItem* inv = smart_cast<CInventoryItem*>(obj))
        inv->m_pInventory = NULL;
    if (obj->H_Parent())
        obj->H_SetParent(NULL, true);

    xrr_force_destroy_object(id);
}

// True when `item_id`'s SERVER entity is still parented to `owner_id`.
//
// A bought item is transferred out of the trader, not destroyed, so getDestroy()
// is not the "already gone" signal: Process_event_reject rewrites ID_Parent
// inline while CInventory::DropItem only erases m_all when the broadcast event
// drains — and a multi-item buy runs inside ONE dispatch drain. The CSE parent
// also covers a real destroy, whose GE_DESTROY is processed inline.
static bool cse_child_of(u16 item_id, u16 owner_id)
{
    // xrr_server_entity: same widening as the container twin — see there.
    CSE_Abstract* se = xrr_server_entity(item_id);
    return se && se->ID_Parent == owner_id;
}

// Resolves the item the sender NAMED, inside the trader it named — answered
// by that id alone, never chained into the section matcher (a named id the
// host cannot honour means "not my entity", not "find something similar").
// Reports the contention when the entity exists but already moved. Mirrors
// container_item_by_id (xrr_container_sync.cpp) exactly, including the
// section-before-parent order: an unrelated entity wearing this id is an id
// collision, not contention — miscounting it as contention would poison the
// divergence metric.
static u16 npc_item_by_id(u16 npc_id, u16 item_id, const char* section,
                          const char* channel, bool report_contention,
                          XrrItemResolve* out_cause = nullptr)
{
    auto fail = [&](XrrItemResolve c) { if (out_cause) *out_cause = c; return u16(-1); };
    if (out_cause) *out_cause = XrrItemResolve::Resolved;

    if (item_id == u16(-1)) return fail(XrrItemResolve::NoEntity);

    // Same lookup widening as container_item_by_id: the alife registry is a
    // subset of the server entity table (the engine NPC bolt lives only in the
    // latter). See the container twin for the trace.
    CSE_Abstract* se = xrr_server_entity(item_id);
    if (!se) return fail(XrrItemResolve::NoEntity);   // never had this id

    if (section && *section && xr_strcmp(se->s_name.c_str(), section) != 0)
    {
        Msg("![xrRazom][possess] %s: id %u is %s here, sender says %s — id collision, ignored",
            channel, item_id, se->s_name.c_str(), section);
        return fail(XrrItemResolve::Collision);
    }

    if (se->ID_Parent != npc_id)
    {
        if (report_contention)
            xrr_note_possession_contended(channel, item_id, se->s_name.c_str(),
                                          npc_id, se->ID_Parent);
        return fail(XrrItemResolve::Contended);
    }

    CObject* obj = Level().Objects.net_Find(item_id);
    if (!obj || obj->getDestroy()) return fail(XrrItemResolve::Dead);
    return item_id;
}

// ── Npc surplus-release mechanic (the unified reconcile's release arm) ──────
// xrr_reconcile_set decides WHAT is surplus; this destroys it under two live-NPC
// ordering constraints: detach from m_all/m_ruck/m_belt + slot + parent
// synchronously BEFORE the async GE_DESTROY, since a freed-but-still-listed item
// is a UAF for the AI best-weapon evaluator; and filter containers in one pass
// rather than per-item DropItem, to avoid an O(n²) CalcTotalWeight cascade.
void xrr_npc_detach_destroy_items(CInventoryOwner* owner, const xr_vector<u16>& to_destroy)
{
    if (!owner || to_destroy.empty()) return;

    // Defensive slot teardown: the kill set is ruck-scoped so nothing here
    // should be slotted — but if an item somehow is, it MUST leave its slot
    // before destruction (see drop_slot_before_destroy).
    for (size_t i = 0; i < to_destroy.size(); ++i)
    {
        CObject* obj = Level().Objects.net_Find(to_destroy[i]);
        if (obj) drop_slot_before_destroy(owner, obj);
    }

    // Build a set for O(1) lookup, then filter each container in one pass.
    xr_set<u16> kill_set;
    for (size_t ki = 0; ki < to_destroy.size(); ++ki)
        kill_set.insert(to_destroy[ki]);
    auto filter = [&kill_set](TIItemContainer& c) {
        c.erase(std::remove_if(c.begin(), c.end(), [&kill_set](PIItem it) {
            return it && kill_set.count(it->object().ID());
        }), c.end());
    };
    filter(owner->inventory().m_all);
    filter(owner->inventory().m_ruck);
    filter(owner->inventory().m_belt);

    for (size_t i = 0; i < to_destroy.size(); ++i)
    {
        CObject* obj = Level().Objects.net_Find(to_destroy[i]);
        if (!obj) continue;
        CInventoryItem* inv = smart_cast<CInventoryItem*>(obj);
        if (inv)  inv->m_pInventory = NULL;
        if (obj->H_Parent()) obj->H_SetParent(NULL, true);
    }
    for (size_t i = 0; i < to_destroy.size(); ++i)
        xrr_force_destroy_object(to_destroy[i]);
}

// ── Peer: Npc-kind snapshot application ─────────────────────────────────────

// Hand the host-sent trade cfg to Lua (xrr_apply_trader_profile →
// trade_manager.trade_init + update on the mirror), so the peer's trade UI
// prices and buy-category gates match the host's real trader profile instead
// of the mirror's trade_generic fallback. Empty cfg = host had no profile;
// keep the local fallback.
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
    // Apply the host's trade profile before the UI opens (idempotent — a
    // duplicate response re-runs trade_init, which no-ops on the same cfg).
    apply_trader_profile(local_id, cfg, cfg_len);

    if (stock)
        s_last_stock_reconcile[host_id] = Device.dwTimeGlobal;
    s_last_reconcile_npc = local_id;
    s_last_reconcile_spawns.clear();
    xrr_reconcile_set(XrrSnapKind::Npc, local_id, items, money,
                      &s_last_reconcile_spawns);

    // Re-assert the mirror's active weapon: a join snapshot populates an empty
    // mirror whose weapon arm is waiting on it (has_pending/settle window).
    // Guarded no-op for non-mirrors (static traders) and mirrors with no
    // desired weapon yet.
    if (XrrNetManager* mgr = XrrNetManager::get())
        mgr->mirrors().rearm(local_id);

    // Stock only: a join full-list apply latching this would suppress the
    // peer's first-open stock solicit — it would never become a restock
    // recipient and would trade against a silently-restocked trader.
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

    // Non-stock (join full-list) sets ALWAYS queue, never applied inline. The
    // drain is what provides the 2/frame heap throttle and stamps the SETTLE
    // window the mirror weapon arm waits on; applying inline when the mirror
    // happens to be online already skips that window, and the arm mints a
    // duplicate weapon shortly after.
    if (!stock)
    {
        mgr->queue_npc_inventory(host_id, std::move(items), money,
                                 cfg ? xr_string(cfg, cfg_len) : xr_string(),
                                 /*stock=*/false);
        return;
    }

    // Consume the trade-UI open on the final chunk, but only for the NPC it was
    // asked for — a restock resync or another trader join sweep must not spend it.
    const bool open_ui = (s_stock_pending_npc == static_cast<u16>(host_id));
    if (open_ui) xrr_trade_clear_stock_pending();

    // A mirror wears the host's id, and static CAI_Trader traders (never
    // mirror-registered) share it too — one number resolves both. The membership
    // arm runs first only so a mirror is never mistaken for a static trader.
    const u16 local_id = static_cast<u16>(host_id);
    CObject*  obj      = mgr->is_host() ? nullptr : mgr->mirrors().resolve_obj(local_id);
    // id 0 is THIS machine's own actor — never a trader (see the same refusal
    // in the queue drain).
    if (!obj && local_id != 0)
    {
        CObject* o = Level().Objects.net_Find(local_id);
        if (o && smart_cast<CInventoryOwner*>(o))
            obj = o;
    }

    if (!obj)
    {
        // Trader mirror not online yet — queue it; the drain resolves it once
        // the mirror materialises.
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

    // Duplicate-response guard: skip the destructive reconcile if one just ran
    // for this trader (crossing responses from a request retry / dialog
    // close-reopen race). Money + synced + UI-open still apply.
    //
    // A CORRECTIVE send always reconciles: it is the host's answer to an
    // id-addressed intent it could not honour, so our mirror is known to be
    // wrong and suppressing it would leave it wrong.
    auto lit = s_last_stock_reconcile.find(host_id);
    const bool reconcile_on_cooldown =
        !corrective &&
        lit != s_last_stock_reconcile.end() &&
        Device.dwTimeGlobal - lit->second < STOCK_RECONCILE_COOLDOWN_MS;

    if (reconcile_on_cooldown)
    {
        apply_trader_profile(local_id, cfg, cfg_len);   // idempotent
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

// ── Host: process peer buy ──────────────────────────────────────────────────
// Trade facts ride the same channels as every other possession change: the
// ownership seam states ITEM_MOVE for a transfer, excluding the trading peer,
// who predicted locally. The stock bulk (CONTAINER_SNAPSHOT kind=Npc) stays the
// authority for the trader's money and for the live-NPC inventory class the fact
// channel deliberately does not carry. NPC_LOCK serializes trader access, so no
// other peer is mid-trade while its trader mirror is between stock syncs.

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

    // Two questions, kept separate: we always own the entity here, but the
    // buyer's avatar may not have materialised yet — that peer still gets its
    // buy honoured, it just degrades to a destroy instead of a transfer.
    const bool can_move = buyer_avatar_id != u16(-1);

    XrrItemResolve cause = XrrItemResolve::Resolved;
    const u16 id = npc_item_by_id(npc_id, snap.item_id, snap.section.c_str(),
                                  "trade-buy", /*report_contention=*/true, &cause);
    if (id != u16(-1))
    {
        // Possession change: the trader's own entity moves into the buyer's
        // avatar — a trade buy, a container take and a ground pickup are
        // literally the same call. The ownership seam states ITEM_MOVE to
        // everyone; the buyer's copy is the dest-self rewrite, its only
        // confirmation — under routing the buyer predicted NOTHING, so a
        // failure here REFUSES rather than destroys: there is no optimistic
        // local take to match, and destroying loses the item for everyone.
        if (can_move && xrr_transfer_item(id, buyer_avatar_id, nullptr, nullptr))
            return;
        Msg("![xrRazom][possess] trade-buy: %s(%u) -> avatar %u REFUSED (%s) — "
            "nothing moved anywhere", snap.section.c_str(), id, buyer_avatar_id,
            can_move ? "transfer failed" : "avatar not materialised");
        return;
    }

    // The XrrItemResolve split. Contention cannot normally happen here —
    // NPC_LOCK keeps a trade single-machine — so a contended id is the host's
    // own trade or a restock racing the intent: the mover's facts / restock
    // resync converge the buyer, no corrective.
    if (cause == XrrItemResolve::Contended)
    {
        Msg("[xrRazom][possess] trade-buy: id %u (%s) already moved out of npc %u — "
            "contention, no corrective", snap.item_id, snap.section.c_str(), npc_id);
        return;
    }

    // Divergence — the buyer named an id that resolves to nothing (or the
    // wrong section). Under a reliable ordered stock snapshot this should be
    // impossible; answer with the trader's real stock, never with a guess, and
    // say so loudly. Bypasses the peer's reconcile cooldown via CORRECTIVE.
    Msg("![xrRazom][possess] trade-buy: id %u (%s) unresolved in npc %u — "
        "divergence, corrective send",
        snap.item_id, snap.section.c_str(), npc_id);
    xrr_send_container_snapshot(buyer, XrrSnapKind::Npc, npc_id, XRR_SNAP_CORRECTIVE);
}

// ── Host: process peer sell ─────────────────────────────────────────────────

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

    // `can_move` gates only ARM 1: transferring needs the avatar to exist,
    // promotion does not — it just needs the id and a parent. So a seller whose
    // avatar has not materialised still keeps its identity through arm 2 (there
    // is by definition no avatar holding the entity in that case, which is
    // exactly arm 2's precondition). Routing it to the fresh-mint fallback
    // instead would orphan a shared id with no mirror_map record — the "mint
    // without recording" defect this path exists to prevent.
    const bool can_move = seller_avatar_id != u16(-1);

    if (snap.item_id != u16(-1))
    {
        // Arm 1: the avatar holds the entity (join gear, a pickup, an earlier
        // container take or trade buy) → transfer it into the trader with the
        // mandatory refresh. GE_TRADE_BUY runs the trader's own
        // CanTakeItem, exactly as the host's own vanilla transfer_item does.
        // The ownership seam states ITEM_MOVE(item → trader) to everyone
        // except the seller.
        if (can_move && xrr_avatar_holds_item(seller_avatar_id, snap.item_id, snap.section.c_str()))
        {
            if (xrr_transfer_item(snap.item_id, npc_id, nullptr, &snap,
                                  u32(-1), u16(-1), static_cast<u32>(seller)))
                return;
            Msg("![xrRazom][possess] trade-sell: %s(%u) avatar %u -> npc %u FAILED — "
                "falling back to a fresh spawn", snap.section.c_str(), snap.item_id,
                seller_avatar_id, npc_id);
        }
        else
        {
            // Arm 2: no entity behind the id — the peer minted this item itself
            // (bolt, craft, unload spill, or a sell that predates transfer
            // support). Promote the reservation into a real entity parented to
            // the trader. A creation into a live NPC emits no fact; other
            // peers converge at their next solicited stock, and NPC_LOCK keeps
            // them out of this trader meanwhile.
            CSE_Abstract* pse = xrr_promote_leased_id(snap.item_id, snap, pos, lvid, gvid, npc_id);
            if (pse)
            {
                xrr_defer_item_props(pse->ID, snap);
                return;
            }
            Msg("![xrRazom][possess] trade-sell: promote of id %u (%s) FAILED — "
                "falling back to a fresh spawn", snap.item_id, snap.section.c_str());
        }
    }

    CALifeSimulator* alife = const_cast<CALifeSimulator*>(ai().get_alife());
    // Baked spawn: trader NPC inventories persist in the host save, so the
    // sold item's condition/addons/upgrades must be on the CSE at spawn — the
    // deferred apply_to alone leaves the CSE at section defaults (naked after
    // a save in the apply window / in the CSE-reading stock rebroadcast).
    CSE_Abstract* se = xrr_spawn_item_with_snapshot(alife, snap, pos, lvid, gvid, npc_id);
    if (!se)
    {
        Msg("![xrRazom] host_process_sell: spawn FAILED sec=%s npc=%u",
            snap.section.c_str(), npc_host_id);
        return;
    }
    xrr_defer_item_props(se->ID, snap);
}

// ── Trade transfer suppression ──────────────────────────────────────────────
// Tracks items currently moving through a trade so CActor::OnItemDrop skips
// the DROP intent for them — otherwise the host spawns a world ghost under the
// seller.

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

// ── Trade transfer notification (called from TransferItem) ──────────────────

void xrr_notify_trade_transfer(u16 from_id, u16 to_id, u16 item_id)
{
    if (!g_pGameLevel) return;
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active()) return;

    CObject* from_obj = Level().Objects.net_Find(from_id);
    CObject* to_obj   = Level().Objects.net_Find(to_id);
    CObject* item_obj = Level().Objects.net_Find(item_id);
    if (!from_obj || !to_obj || !item_obj) return;

    // One side must be the actor, the other a LIVE NPC.
    CActor* actor_from = smart_cast<CActor*>(from_obj);
    CActor* actor_to   = smart_cast<CActor*>(to_obj);

    CInventoryOwner* npc_owner = nullptr;
    u16 npc_id = 0;
    bool item_removed_from_npc = false;

    if (actor_from && !actor_to)
    {
        // Actor → NPC (player sells): item ADDED to NPC
        CEntityAlive* ea = smart_cast<CEntityAlive*>(to_obj);
        if (!ea || !ea->g_Alive()) return;
        npc_owner = smart_cast<CInventoryOwner*>(to_obj);
        npc_id = to_id;
        item_removed_from_npc = false;
    }
    else if (!actor_from && actor_to)
    {
        // NPC → Actor (player buys): item REMOVED from NPC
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

    // Mark item as in-trade so the OnItemDrop the engine's GE_TRADE_SELL/BUY
    // events trigger skips the DROP intent.
    s_trade_suppressed_items[item_id] = Device.dwTimeGlobal;

    // The NPC's id is the host's id on every machine.
    const u32 npc_host_id = npc_id;

    // The host's own trade needs no broadcast of its own — the vanilla
    // TransferItem path arms no world suppression, so the ownership seam
    // states it as ITEM_MOVE (buy: item → host actor; sell: item → trader).
    // A buy names the trader's item; a sell hands over our own, blob and all.
    if (!mgr->is_host())
    {
        if (item_removed_from_npc)
            xrr_send_trader_buy(npc_host_id, XrrItemSnapshot::matcher_of(itm));
        else
            xrr_send_trader_sell(npc_host_id, XrrItemSnapshot::from_item(itm));
    }
}

// ── Host: restock detection (buy_supplies hook) ────────────────────────────

// A restock is a WHOLESALE REPLACEMENT: CPurchaseList::process destroys the
// trader's existing ruck before spawning the new stock, so a stream of "item
// added" deltas cannot bring a peer up to date — it would keep every destroyed
// item forever. A full resync lets the id-keyed reconcile pair survivors, adopt
// new items and release the surplus in spawn-before-destroy order, which a delta
// batch cannot guarantee. Resync target: the peers this stock was ever sent to.
static xr_map<u16, xr_set<u32>> s_stock_recipients;   // npc_id → connections

struct PendingRestock
{
    u16 npc_id;
    u32 deadline;
};

static xr_vector<PendingRestock> s_pending_restocks;
// buy_supplies' spawns reach CInventory (what the stock serializer walks) a few
// frames later, and its DestroyObject()s drain on the same schedule — the resync
// has to wait for both, or it ships a mix of dying and not-yet-present items.
static constexpr u32 RESTOCK_RESYNC_DELAY_MS = 800;

// npc_id → peer awaiting a deferred stock snapshot: its stock request
// triggered (or raced) a buy_supplies restock, so the response waits for the
// resync tick where the new items have materialized in CInventory.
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

// Engine-bridge (CUIGameSP::StartTrade): self-gating peer-side first-trade
// stock request so the UI file carries no session logic. Returns true when a
// request was just sent — the caller defers opening the trade UI (the stock
// response reopens it via the open-pending flag).
bool xrr_trade_request_stock_if_needed(u16 npc_local_id)
{
    if (xrr_trade_is_open_pending()) return false;   // response-driven reopen in flight

    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active() || mgr->is_host()) return false;

    const u32 host_id = npc_local_id;                // shared id space (wave 5)
    if (xrr_trade_is_synced(host_id)) return false;  // deltas keep it current

    // In-flight gate: the response can lag (host may defer it behind a
    // buy_supplies restock), and trade-button spam must not send duplicate
    // requests — two responses crossing the spawn-materialization window
    // double-spawn the entire stock (see the reconcile cooldown in
    // xrr_npc_snapshot_arrived). Keep the UI deferred; re-request only if the
    // response looks lost.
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
    xrr_schedule_trade_open(npc_local_id);   // stock still fresh — open straight away
}

void xrr_host_restock_schedule(u16 npc_id)
{
    if (!g_pGameLevel) return;
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host() || !mgr->is_session_active()) return;

    // No "did it actually restock?" pre-check: trade_manager.update already
    // gates on resupply_time and returns BEFORE npc:buy_supplies
    // (trade_manager.script:137-154), so reaching this hook means a real restock
    // ran. A children-count growth check would not do: a destroy-then-respawn
    // restock does not guarantee growth, and the resync would be swallowed
    // silently.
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

        // Everyone who ever received this trader's stock needs the replacement,
        // plus any peer whose request was parked on this restock (see
        // handle_container_open kind=Npc) — flushed unconditionally so its trade UI never
        // hangs on stock_pending.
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

        if (targets.empty()) continue;   // nobody is looking at this trader

        // Corrective: the peer's mirror is known stale, so this must reconcile
        // even inside STOCK_RECONCILE_COOLDOWN_MS. A restock is a wholesale
        // replacement and MUST stay a set reconcile (spawn-before-destroy
        // pairing over recycled ids) — never a fact stream.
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

// ── Outbound sends (peer → host) ────────────────────────────────────────────

void xrr_request_trader_stock(u16 local_npc_id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || mgr->is_host()) return;

    // Shared id space: a mirror wears the host id, so the local id IS the host
    // id. Not the pending lock id — the same number in the simple case, and the
    // wrong one once a lock can be re-pointed mid-request.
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

// ── Cleanup ─────────────────────────────────────────────────────────────────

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

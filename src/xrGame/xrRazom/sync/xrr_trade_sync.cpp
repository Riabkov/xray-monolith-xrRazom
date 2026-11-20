#include "stdafx.h"
#include "pch_script.h"
#include "xrr_trade_sync.h"
#include "xrr_item_snapshot.h"
#include "xrr_npc_lock.h"
#include "xrr_container_sync.h"
#include "xrr_container_intent.h"
#include "xrr_item_facts_host.h"
#include "../ai/xrr_ai_broadcast.h"
#include "../net/xrr_net_manager.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_lifetime.h"
#include "../core/xrr_lua_call.h"
#include "../core/xrr_roles.h"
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

// A TTL, not a latch: the peer's stock solicit is what triggers the host's lazy
// restock check, so a permanent latch would leave the trader stale forever.
static constexpr u32 TRADER_SYNC_TTL_MS = 5000;
static constexpr u32 STOCK_REQUEST_RETRY_MS = 5000;

struct PeerTradeLevelState
{
    bool trade_open_pending = false;
    u16  stock_pending_npc  = u16(-1);
    u32  stock_request_sent_ms = 0;
    xr_map<u32, u32> synced_traders;   // host_id → stock-apply time
    // Deferred trade UI open, from the frame polls, never inside the reply's dispatch.
    // Items still landing fill the open window through the arrival refresh.
    u16  pending_trade_npc  = u16(-1);
};
static XrrPerLevel<PeerTradeLevelState> s_peer_level;

bool xrr_trade_is_open_pending()         { return s_peer_level->trade_open_pending; }
u16  xrr_trade_stock_pending_npc()       { return s_peer_level->stock_pending_npc; }
void xrr_trade_clear_stock_pending()     { s_peer_level->stock_pending_npc = u16(-1); }
bool xrr_trade_is_synced(u32 host_id)
{
    xr_map<u32, u32>& synced = s_peer_level->synced_traders;
    auto it = synced.find(host_id);
    if (it == synced.end()) return false;
    if (Device.dwTimeGlobal - it->second < TRADER_SYNC_TTL_MS) return true;
    synced.erase(it);
    return false;
}

// Deferred trade UI open

u16 xrr_trade_deferred_open_npc() { return s_peer_level->pending_trade_npc; }

void xrr_schedule_trade_open(u16 npc_id)
{
    s_peer_level->pending_trade_npc = npc_id;
}

void xrr_tick_trade_open()
{
    if (s_peer_level->pending_trade_npc == u16(-1)) return;

    u16 npc_id = s_peer_level->pending_trade_npc;
    s_peer_level->pending_trade_npc = u16(-1);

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
    s_peer_level->trade_open_pending = true;
    game_sp->StartTrade(actor_owner, npc_owner);
    s_peer_level->trade_open_pending = false;
}

// Peer: the trader's ready reply

// Empty cfg = the host trader has no profile; the mirror keeps its local fallback.
static void apply_trader_profile(u16 npc_id, const char* cfg, size_t len)
{
    if (!cfg || len == 0) return;
    XrrNetManager* mgr = XrrNetManager::get();
    lua_State* L = mgr ? mgr->lua_state() : nullptr;
    if (!L) return;
    lua_pushnumber(L, npc_id);
    lua_pushlstring(L, cfg, len);
    xrr_lua_call_safe(L, "xrr_apply_trader_profile", 2);
}

void xrr_trader_ready_arrived(u16 npc_id, u32 money, const char* cfg, size_t cfg_len)
{
    if (!g_pGameLevel) return;
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr) return;

    const bool open_ui = (s_peer_level->stock_pending_npc == npc_id);
    if (open_ui) xrr_trade_clear_stock_pending();

    // A static CAI_Trader is never mirror-registered but shares the host id too.
    CObject* obj = mgr->is_host() ? nullptr : mgr->mirrors().resolve_obj(npc_id);
    // id 0 is THIS machine's own actor.
    if (!obj && npc_id != 0)
        obj = Level().Objects.net_Find(npc_id);
    CInventoryOwner* owner = obj ? smart_cast<CInventoryOwner*>(obj) : nullptr;
    if (!owner)
    {
        Msg("![xrRazom] trader_ready: npc %u not here — profile dropped, the next trade asks again",
            npc_id);
        return;
    }

    apply_trader_profile(npc_id, cfg, cfg_len);
    owner->set_money(money, false);
    s_peer_level->synced_traders[npc_id] = Device.dwTimeGlobal;
    if (open_ui)
        xrr_schedule_trade_open(npc_id);

    Msg("[xrRazom] trader_ready: npc=%u money=%u open_ui=%d", npc_id, money, open_ui ? 1 : 0);
}

// Companion item bookkeeping (axr_companions' assigned items) is Lua's. An
// absent hook allows the move.
static bool companion_item_hook(pcstr fn, u16 npc_id, u16 item_id, bool to_npc)
{
    lua_State* L = ai().script_engine().lua();
    if (!L) return true;
    lua_getglobal(L, fn);
    if (!lua_isfunction(L, -1)) { lua_pop(L, 1); return true; }
    lua_pushnumber(L, npc_id);
    lua_pushnumber(L, item_id);
    lua_pushboolean(L, to_npc);
    if (!xrr_lua_pcall(L, 3, 1, fn)) return true;
    const bool allowed = lua_toboolean(L, -1) != 0;
    lua_pop(L, 1);
    return allowed;
}

// Host: process peer buy

void xrr_host_process_buy(XrrHost&, u32 npc_host_id, const XrrItemSnapshot& snap,
                          HSteamNetConnection buyer, u16 buyer_avatar_id)
{
    if (!g_pGameLevel) return;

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
        if (!companion_item_hook("xrr_companion_item_take_allowed", npc_id, id, false))
        {
            Msg("[xrRazom][companion] trade-buy: %s(%u) is not assigned to companion %u — refused",
                snap.section.c_str(), id, npc_id);
            return;
        }
        // The buyer predicted nothing, so a failure refuses rather than destroys.
        if (can_move && xrr_transfer_item(id, buyer_avatar_id, nullptr, nullptr))
        {
            companion_item_hook("xrr_companion_item_moved", npc_id, id, false);
            return;
        }
        Msg("![xrRazom][possess] trade-buy: %s(%u) -> avatar %u REFUSED (%s) — "
            "nothing moved anywhere", snap.section.c_str(), id, buyer_avatar_id,
            can_move ? "transfer failed" : "avatar not materialised");
        return;
    }

    Msg("![xrRazom][possess] trade-buy: id %u (%s) unresolved in npc %u (cause %u)",
        snap.item_id, snap.section.c_str(), npc_id, u32(cause));
    if (xrr_item_resolve_diverged(cause))
        xrr_restate_item_to_sender(snap.item_id, snap.section.c_str(),
                                   static_cast<u32>(buyer), "trade-buy");
}

// Host: process peer sell

void xrr_host_process_sell(XrrHost&, u32 npc_host_id, const XrrItemSnapshot& snap,
                           HSteamNetConnection seller, u16 seller_avatar_id)
{
    if (!g_pGameLevel) return;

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
            {
                companion_item_hook("xrr_companion_item_moved", npc_id, snap.item_id, true);
                return;
            }
            Msg("![xrRazom][possess] trade-sell: %s(%u) avatar %u -> npc %u FAILED — "
                "nothing moved anywhere", snap.section.c_str(), snap.item_id,
                seller_avatar_id, npc_id);
            return;
        }
        else
        {
            if (xrr_server_entity(snap.item_id))
            {
                xrr_restate_item_to_sender(snap.item_id, snap.section.c_str(),
                                           static_cast<u32>(seller), "trade-sell");
                return;
            }
            // No entity behind the id: the peer minted this item itself. Other
            // peers get it as a creation row.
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

// Outbound sends (peer → host)

static void peer_request_trader_stock(XrrPeer& peer, u16 npc_id)
{
    Msg("[xrRazom] request_trader_stock: id=%u", u32(npc_id));

    XrrWriter writer;
    writer.w_u8(static_cast<u8>(XrrSnapKind::Npc));
    // The caller's id, not the pending lock's: a lock can be re-pointed mid-request.
    writer.w_u32(npc_id);
    peer.net.send_to_host_reliable(XrrMsgType::CONTAINER_OPEN, writer.buf);
}

static void peer_send_trade_intent(XrrPeer& peer, u8 intent, u32 npc_host_id,
                                   const XrrItemSnapshot& snap)
{
    XrrWriter writer;
    writer.w_u8(intent);
    writer.w_u32(npc_host_id);
    snap.write(writer);
    peer.net.send_to_host_reliable(XrrMsgType::ITEM_INTENT, writer.buf);
}

void xrr_send_trader_buy(u32 npc_host_id, const XrrItemSnapshot& snap)
{
    if (XrrPeer* peer = xrr_peer())
        peer_send_trade_intent(*peer, XRR_INTENT_BUY, npc_host_id, snap);
}

// Trade transfer notification

void xrr_notify_trade_transfer(u16 from_id, u16 to_id, u16 item_id)
{
    if (!g_pGameLevel) return;
    XrrPeer* peer = xrr_peer();
    if (!xrr_host() && !peer) return;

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
    if (peer)
    {
        if (item_removed_from_npc)
            peer_send_trade_intent(*peer, XRR_INTENT_BUY, npc_host_id, XrrItemSnapshot::matcher_of(itm));
        else
            peer_send_trade_intent(*peer, XRR_INTENT_SELL, npc_host_id, XrrItemSnapshot::from_item(itm));
    }
}

// Peer: stock request

// True when a request is in flight; the caller defers the trade UI, and the stock
// response reopens it.
bool xrr_trade_request_stock_if_needed(u16 npc_id)
{
    if (xrr_trade_is_open_pending()) return false;   // response-driven reopen in flight

    XrrPeer* peer = xrr_peer();
    if (!peer) return false;

    xrr_note_open_partner(npc_id);

    if (xrr_trade_is_synced(npc_id)) return false;

    // Trade-button spam must not send duplicate requests.
    if (s_peer_level->stock_pending_npc == npc_id &&
        Device.dwTimeGlobal - s_peer_level->stock_request_sent_ms < STOCK_REQUEST_RETRY_MS)
        return true;

    s_peer_level->stock_pending_npc     = npc_id;
    s_peer_level->stock_request_sent_ms = Device.dwTimeGlobal;
    peer_request_trader_stock(*peer, npc_id);
    return true;
}

void xrr_trade_open_after_lock(u16 npc_id)
{
    if (xrr_trade_request_stock_if_needed(npc_id))
        return;                              // the stock response opens the window
    xrr_schedule_trade_open(npc_id);
}

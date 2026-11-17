#include "stdafx.h"
#include "pch_script.h"
#include "../core/xrr_lua_call.h"
#include "../core/xrr_engine_bridge.h"
#include "xrr_net_rpc.h"
#include "xrr_net_manager.h"
#include "../core/xrr_buf.h"
#include "../sync/xrr_npc_lock.h"
#include "../sync/xrr_npc_info_sync.h"
#include "../sync/xrr_pstor_serialize.h"
#include "../sync/xrr_trade_sync.h"
#include "../sync/xrr_container_sync.h"
#include "../sync/xrr_container_intent.h"
#include "../sync/xrr_item_snapshot.h"
#include "../sync/xrr_pda_sync.h"
#include "../sync/xrr_item_facts_host.h"
#include "../sync/xrr_item_facts.h"
#include "../sync/xrr_entity_release.h"
#include "../sync/xrr_possession.h"
#include "../player/xrr_peer_data.h"
#include "Level.h"
#include "Actor.h"
#include "InventoryOwner.h"
#include "AI_PhraseDialogManager.h"
#include "inventory_item.h"
#include "entity_alive.h"
#include "../player/xrr_player_manager.h"
#include "xrr_rpc_npc_trade.h"

// Container sync handlers

// u16(-1) while the peer's avatar has not materialised: the possession change
// then degrades to destroy / spawn.
static u16 sender_avatar_id(XrrNetManager* mgr, HSteamNetConnection sender)
{
    if (!mgr || !mgr->is_host()) return u16(-1);
    const u64 netid = mgr->get_player_manager()->netid_by_conn(sender);
    return netid ? mgr->dummies().avatar_id(netid) : u16(-1);
}

static void handle_container_open(lua_State* L, XrrReader& rd, HSteamNetConnection sender)
{
    const u8  kind = rd.r_u8();
    const u32 id32 = rd.r_u32();
    const u16 id   = static_cast<u16>(id32);
    auto* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host()) return;

    if (kind == static_cast<u8>(XrrSnapKind::Npc))
    {
        // A stock request without the NPC lock is stale.
        if (!xrr_npc_lock_is_held_by(id32, sender))
        {
            Msg("![xrRazom] container_open: peer does not hold lock for npc=%u", id32);
            return;
        }

        // Vanilla restocks only on host-actor proximity or dialog.
        lua_pushnumber(L, id32);
        xrr_lua_call_safe(L, "xrr_prepare_trader_stock", 1);

        // The reply follows the restock's own rows and facts on the wire, and the
        // parts it mints need the restock's client objects.
        if (!xrr_npc_inventory_converged(id))
        {
            xrr_schedule_trader_ready(id, sender);
            Msg("[xrRazom] container_open: npc=%u inventory not converged, response deferred",
                id32);
            return;
        }

        xrr_send_container_ready(sender, XrrSnapKind::Npc, id);
        return;
    }

    if (kind == static_cast<u8>(XrrSnapKind::Corpse))
    {
        // A dead player's body holds their real gear, not an NPC's death drop.
        if (!xrr_is_player_dummy(id))
        {
            lua_pushnumber(L, id);
            xrr_lua_call_safe(L, "xrr_ensure_corpse_loot", 1);
        }
        // alife():create() items need a server tick to reach the inventory.
        xrr_schedule_deferred_box_send(sender, id, /*kind=*/1);
        return;
    }

    // Box: the box-open callback runs host-side so mod loot generators spawn
    // where alife works. `who` = the peer's avatar, 0 if not materialised.
    const u16 avatar = sender_avatar_id(mgr, sender);
    lua_pushnumber(L, id);
    lua_pushnumber(L, avatar == u16(-1) ? 0 : avatar);
    if (!xrr_lua_call_safe(L, "xrr_host_dispatch_box_open", 2))
        Msg("![xrRazom] container_open: xrr_host_dispatch_box_open missing — box "
            "%u serves whatever is already inside it", id);

    // Freshly generated items, treasure included, are on the CSE but not yet in the
    // live m_items whose parts the reply mints, so poll past the pre-creation count.
    const bool is_treasure = xrr_lua_call_bool(L, "xrr_is_treasure_box", id);
    const u32  pending_new = xrr_creations_pending_for_parent(id);
    xrr_schedule_deferred_box_send(sender, id, /*kind=*/0,
                                   /*poll=*/is_treasure || pending_new > 0, pending_new);
}

void xrr_handle_container_intent(lua_State* L, u8 op, XrrReader& rd, HSteamNetConnection sender)
{
    const auto kind   = static_cast<XrrIntentContKind>(rd.r_u8());
    const u32 cont_id = rd.r_u32();

    // DETACH_ADDON, UNLOAD and DISASSEMBLE are requests, never relayed: the
    // result reaches every peer through the fact channel.
    if (op == XRR_INTENT_DETACH_ADDON)
    {
        const u8 typ = rd.r_u8();
        XrrItemSnapshot snap;
        if (!snap.read(rd)) return;
        auto* mgr = XrrNetManager::get();
        if (mgr && mgr->is_host())
            xrr_host_container_detach_addon(L, sender, kind, static_cast<u16>(cont_id), typ, snap);
        return;
    }

    if (op == XRR_INTENT_UNLOAD)
    {
        XrrItemSnapshot snap;
        if (!snap.read(rd)) return;
        auto* mgr = XrrNetManager::get();
        if (mgr && mgr->is_host())
            xrr_host_container_unload(sender, kind, static_cast<u16>(cont_id), snap);
        return;
    }

    // Parts land in the container, the item's parent.
    if (op == XRR_INTENT_DISASSEMBLE)
    {
        const u16  item_id = rd.r_u16();
        XrrStrView sec_sv  = rd.r_str();
        XrrStrView tool_sv = rd.r_str();
        if (!rd.good()) return;
        char sec[128], tool[128];
        xrr_copy_strview(sec, sec_sv);
        xrr_copy_strview(tool, tool_sv);

        auto* mgr = XrrNetManager::get();
        if (!mgr || !mgr->is_host()) return;
        const u64 netid = mgr->get_player_manager()->netid_by_conn(sender);
        xrr_host_container_disassemble(L, sender, kind, static_cast<u16>(cont_id),
                                       item_id, sec, tool,
                                       netid ? mgr->dummies().avatar_id(netid) : u16(-1));
        return;
    }

    // A report, not a request: the peer already wrote the field.
    if (op == XRR_INTENT_CONTAINER_MUTATE)
    {
        const u16 item_id = rd.r_u16();
        const u16 mask    = rd.r_u16();
        PeerInventoryItem diff;
        if (!xrr_read_inv_fields(rd, mask, diff) || !rd.good()) return;

        auto* mgr = XrrNetManager::get();
        if (!mgr || !mgr->is_host()) return;

        // Only on an item nobody carries. The classifier answers Player for a
        // dead avatar, which is corpse loot too.
        const u16 ALLOWED = INV_F_REMAINING_USES | INV_F_CONDITION | INV_F_SE_DATA;
        CSE_Abstract* se = xrr_server_entity(item_id);
        const XrrHolder holder = xrr_classify_holder(static_cast<u16>(cont_id));
        CEntityAlive* holder_ea = holder.live ? smart_cast<CEntityAlive*>(holder.live) : nullptr;
        const bool dead_avatar = holder.cls == XrrHolderClass::Player && holder_ea
                              && !holder_ea->g_Alive();
        if ((mask & ~ALLOWED) || !se || se->ID_Parent != cont_id ||
            !(holder.is_container() || dead_avatar))
        {
            Msg("![xrRazom] container_mutate: refused item=%u cont=%u mask=0x%04X",
                item_id, cont_id, mask);
            return;
        }

        // Remaining uses live only on the live object, never on the CSE.
        CObject* obj = Level().Objects.net_Find(item_id);
        CInventoryItem* itm = obj ? smart_cast<CInventoryItem*>(obj) : nullptr;
        if (!itm && (mask & INV_F_REMAINING_USES))
        {
            Msg("![xrRazom] container_mutate: item=%u cont=%u offline on host — uses write dropped",
                item_id, cont_id);
            return;
        }

        if (!xrr_apply_item_state(item_id, mask, diff)) return;

        // Re-read, not forwarded: apply may have clamped them.
        XrrItemSnapshot snap = itm
            ? XrrItemSnapshot::from_item(itm, /*with_se_data=*/false)
            : xrr_item_snapshot_of_se(se, /*with_se_data=*/false);
        if (mask & INV_F_SE_DATA) snap.se_data_blob = diff.se_data_blob;
        xrr_forward_item_state(item_id, mask, snap, sender);
        return;
    }

    auto* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host())
    {
        Msg("![xrRazom] container intent op %u reached a peer — retired direction, dropped",
            op);
        return;
    }

    // u16(-1) = avatar not materialised: a PUT degrades, a TAKE refuses.
    const u64 netid = mgr->get_player_manager()->netid_by_conn(sender);
    const u16 taker_avatar_id = netid ? mgr->dummies().avatar_id(netid) : u16(-1);

    if (op == XRR_INTENT_TAKE)
    {
        const u16 count = rd.r_u16();
        xr_vector<std::pair<u16, xr_string>> items;
        items.reserve(count);
        for (u16 i = 0; i < count && rd.good(); ++i)
        {
            const u16   iid = rd.r_u16();
            XrrStrView  sv  = rd.r_str();
            char sec[128];
            xrr_copy_strview(sec, sv);
            items.emplace_back(iid, sec);
        }
        if (!rd.good() || items.empty()) return;
        // Its facts include the sender, whose ITEM_MOVE is its only confirmation;
        // a PUT's exclude it.
        xrr_apply_container_take(static_cast<u16>(cont_id), items,
                                 taker_avatar_id, static_cast<u32>(sender));
        return;   // refresh scheduled inside the apply
    }

    XrrItemSnapshot snap;
    if (!snap.read(rd)) return;

    xrr_apply_container_put(static_cast<u16>(cont_id), snap,
                            taker_avatar_id, static_cast<u32>(sender));

    xrr_schedule_container_refresh(static_cast<u16>(cont_id));
}

// NPC lock handlers

// Deliberately not IsTalkEnabled(): xr_meet drives it from the HOST actor's
// proximity. The usability rule runs in Lua with the peer's proxy as the actor.
static bool host_can_peer_interact(lua_State* L, u32 npc_host_id,
                                   HSteamNetConnection sender, XrrLockPurpose purpose)
{
    CObject* npc_obj = Level().Objects.net_Find(static_cast<u16>(npc_host_id));
    if (!npc_obj)
    {
        Msg("[xrRazom] peer interact gate: npc %u not found", npc_host_id);
        return false;
    }

    CEntityAlive* npc_ea = smart_cast<CEntityAlive*>(npc_obj);
    if (!npc_ea || !npc_ea->g_Alive())
    {
        Msg("[xrRazom] peer interact gate: npc %u not alive", npc_host_id);
        return false;
    }

    // Hostility is judged against the peer's proxy; with no proxy, allow.
    auto* mgr = XrrNetManager::get();
    if (mgr)
    {
        u64 netid = mgr->get_player_manager()->netid_by_conn(sender);
        const u16 proxy_hid = (netid != 0) ? mgr->dummies().avatar_id(netid) : u16(-1);
        if (proxy_hid != u16(-1))
        {
            CObject*      proxy_obj = Level().Objects.net_Find(proxy_hid);
            CEntityAlive* proxy_ea  = smart_cast<CEntityAlive*>(proxy_obj);
            if (proxy_ea && npc_ea->is_relation_enemy(proxy_ea))
            {
                Msg("[xrRazom] peer interact gate: npc %u enemy to proxy %u", npc_host_id, proxy_hid);
                return false;
            }

            // A conversation rule only: trading at range is what trade mods are for.
            // A missing function or eval error allows.
            if (proxy_ea && L && purpose == XRR_LOCK_TALK)
            {
                lua_getglobal(L, "xrr_can_peer_talk");
                if (lua_isfunction(L, -1))
                {
                    lua_pushnumber(L, npc_host_id);
                    lua_pushnumber(L, proxy_hid);
                    if (xrr_lua_pcall(L, 2, 1, "NpcLock: xrr_can_peer_talk()"))
                    {
                        const bool ok = lua_toboolean(L, -1) != 0;
                        lua_pop(L, 1);
                        if (!ok) return false;
                    }
                }
                else
                    lua_pop(L, 1);
            }
        }
    }

    return true;
}

// The mirror runs no binder schemes, so pstor-based dialog preconditions are
// blind on the peer; the grant carries the host's NPC pstor. u16 count + pairs.
static void write_npc_pstor_blob(lua_State* L, u32 npc_host_id, XrrWriter& w)
{
    const size_t count_off = w.buf.size();
    w.w_u16(0);
    u16 count = 0;

    lua_getglobal(L, "xrr_get_npc_pstor");
    if (!lua_isfunction(L, -1)) { lua_pop(L, 1); return; }
    lua_pushnumber(L, npc_host_id);
    if (!xrr_lua_pcall(L, 1, 1, "NpcLock: xrr_get_npc_pstor()")) return;
    if (!lua_istable(L, -1)) { lua_pop(L, 1); return; }

    lua_pushnil(L);
    while (lua_next(L, -2) != 0)
    {
        // Not lua_isstring: lua_tolstring converts a numeric key in place and corrupts lua_next.
        if (lua_type(L, -2) == LUA_TSTRING)
        {
            size_t klen = 0;
            const char* key = lua_tolstring(L, -2, &klen);
            const int vt = lua_type(L, -1);
            if (!pstor_strip_key(key, klen) &&
                vt != LUA_TFUNCTION && vt != LUA_TUSERDATA && vt != LUA_TTHREAD)
            {
                pstor_write_lua_str(w, key, klen);
                pstor_write_value(w, L, -1, 3);
                ++count;
            }
        }
        lua_pop(L, 1);
    }
    lua_pop(L, 1);  // pstor table

    pstor_patch_u16(w.buf, count_off, count);
}

// xr_meet sets its meet_dialog pick only on the host NPC; a mirror's binder never
// runs it. Empty = none.
static void write_npc_start_dialog(u32 npc_host_id, XrrWriter& w)
{
    CObject* obj = Level().Objects.net_Find(static_cast<u16>(npc_host_id));
    auto* dm = smart_cast<CAI_PhraseDialogManager*>(obj);
    w.w_str(dm ? dm->GetStartDialog().c_str() : nullptr);
}

static void apply_npc_start_dialog(u16 npc_id, const XrrStrView& dialog)
{
    CObject* obj = Level().Objects.net_Find(npc_id);
    auto* dm = smart_cast<CAI_PhraseDialogManager*>(obj);
    if (!dm) return;
    // A docked "" is non-null, and UpdateAvailableDialogs would add a dialog named "".
    const shared_str id = dialog.len ? shared_str(xr_string(dialog.ptr, dialog.len).c_str()) : shared_str();
    dm->SetStartDialog(id);
    Msg("[xrRazom] NPC_LOCK_RESULT: start dialog '%s' -> local_id=%u", id.size() ? id.c_str() : "<none>", npc_id);
}

static void handle_npc_lock(lua_State* L, XrrReader& rd, HSteamNetConnection sender)
{
    u32 npc_host_id = rd.r_u16();
    auto* mgr = XrrNetManager::get();
    if (!mgr) return;

    if (mgr->is_host())
    {
        // Only the peer→host request carries the purpose byte.
        const auto purpose = static_cast<XrrLockPurpose>(rd.r_u8());

        // The only gate on the peer talk path: ResumeTalkDialog checks nothing.
        if (!host_can_peer_interact(L, npc_host_id, sender, purpose))
        {
            XrrWriter wr;
            wr.w_u32(npc_host_id);
            wr.w_u8(2);  // 2 = refused: not talkable / hostile to this peer
            mgr->send_rpc_to_conn(sender, XrrMsgType::NPC_LOCK_RESULT, wr.buf);
            Msg("[xrRazom] handle_npc_lock HOST: talk REFUSED npc_host_id=%u (not talkable / hostile to peer)", npc_host_id);

            // Vanilla's snd_on_use line for a non-talkable NPC, voiced to the proxy.
            // A trade request was no use-press, so it stays silent.
            const u64 netid     = mgr->get_player_manager()->netid_by_conn(sender);
            const u16 proxy_hid = (netid != 0) ? mgr->dummies().avatar_id(netid) : u16(-1);
            if (proxy_hid != u16(-1) && purpose == XRR_LOCK_TALK)
            {
                lua_pushnumber(L, npc_host_id);
                lua_pushnumber(L, proxy_hid);
                xrr_lua_call_safe(L, "xrr_on_peer_npc_talk_refused", 2);
            }
            return;
        }

        bool granted = xrr_npc_lock_try(npc_host_id, sender);

        Msg("[xrRazom] handle_npc_lock HOST: npc_host_id=%u granted=%s", npc_host_id, granted ? "yes" : "no");

        XrrWriter wr;
        wr.w_u32(npc_host_id);
        wr.w_u8(granted ? 1 : 0);
        if (granted)
        {
            write_npc_pstor_blob(L, npc_host_id, wr);
            write_npc_start_dialog(npc_host_id, wr);
        }
        mgr->send_rpc_to_conn(sender, XrrMsgType::NPC_LOCK_RESULT, wr.buf);

        if (granted)
        {
            xrr_npc_busy_add(static_cast<u16>(npc_host_id));

            CObject* obj = Level().Objects.net_Find(static_cast<u16>(npc_host_id));
            if (obj)
            {
                CInventoryOwner* owner = smart_cast<CInventoryOwner*>(obj);
                if (owner)
                {
                    owner->DisableTalk();
                    owner->DisableTrade();
                }
            }

            XrrWriter bcast;
            bcast.w_u16(static_cast<u16>(npc_host_id));
            mgr->send_rpc_all_except(sender, XrrMsgType::NPC_LOCK, bcast.buf);

            // Vanilla sets after_first_meet only on the host actor's own use. A
            // trade lock is no meeting: the peer may be a level away.
            if (purpose == XRR_LOCK_TALK)
            {
                lua_pushnumber(L, npc_host_id);
                xrr_lua_call_safe(L, "xrr_on_peer_npc_talk", 1);
            }
        }
        return;
    }

    const u16 npc_id = static_cast<u16>(npc_host_id);

    xrr_npc_busy_add(npc_id);

    CObject* obj = Level().Objects.net_Find(npc_id);
    if (obj)
    {
        CInventoryOwner* owner = smart_cast<CInventoryOwner*>(obj);
        if (owner)
        {
            owner->DisableTalk();
            owner->DisableTrade();
            Msg("[xrRazom] handle_npc_lock PEER: disabled talk on id=%u", npc_id);
        }
    }
}

static void handle_npc_lock_result(lua_State* L, XrrReader& rd)
{
    u32 npc_host_id = rd.r_u32();
    u8  result      = rd.r_u8();
    auto* mgr = XrrNetManager::get();
    if (!mgr) return;

    Msg("[xrRazom] handle_npc_lock_result PEER: npc_host_id=%u result=%s",
        npc_host_id, (result == 1) ? "GRANTED" : (result == 2) ? "REFUSED" : "BUSY");

    // A stale grant would be routed by the current purpose; hand it back.
    if (npc_host_id != xrr_pending_npc_lock_host_id())
    {
        Msg("[xrRazom] handle_npc_lock_result: stale grant for npc=%u (we now want %u) — returning it",
            npc_host_id, xrr_pending_npc_lock_host_id());
        if (result == 1)
            xrr_send_npc_unlock(npc_host_id);
        return;
    }

    if (result == 1)
    {
        // Before resuming the dialog, so the phrase list sees the host's pstor.
        if (rd.good())
        {
            const u16 npc_id = static_cast<u16>(npc_host_id);

            const u16 count = rd.r_u16();
            u16 applied = 0;
            for (u16 i = 0; rd.good() && i < count; ++i)
            {
                XrrStrView key = rd.r_str();
                pstor_read_value(rd, L);
                lua_getglobal(L, "xrr_install_npc_pstor_var");
                if (lua_isfunction(L, -1))
                {
                    lua_pushnumber(L, npc_id);
                    lua_pushlstring(L, key.ptr, key.len);
                    lua_pushvalue(L, -4);
                    if (xrr_lua_pcall(L, 3, 0, "xrr_install_npc_pstor_var"))
                        ++applied;
                }
                else
                    lua_pop(L, 1);
                lua_pop(L, 1);                             // value
            }
            if (count)
                Msg("[xrRazom] NPC_LOCK_RESULT: npc pstor snapshot %u/%u vars -> local_id=%u",
                    applied, count, npc_id);
        }

        const XrrStrView start_dialog = rd.r_str();
        if (rd.good())
            apply_npc_start_dialog(static_cast<u16>(npc_host_id), start_dialog);

        if (xrr_pending_npc_lock_purpose() == XRR_LOCK_TRADE)
        {
            xrr_trade_lock_granted();
            xrr_trade_open_after_lock(static_cast<u16>(npc_host_id));
        }
        else if (g_pGameLevel)
        {
            CActor* actor = smart_cast<CActor*>(Level().CurrentEntity());
            if (actor)
                actor->ResumeTalkDialog();
        }
    }
    else if (result == 2)
    {
        // Refused: not talkable for us, which vanilla answers silently.
        xrr_clear_pending_npc_lock();
    }
    else
    {
        xrr_clear_pending_npc_lock();
        xrr_lua_call_safe(L, "xrr_on_npc_lock_denied", 0);
    }
}

static void xrr_enable_npc_talk(u32 npc_host_id)
{
    const u16 npc_id = static_cast<u16>(npc_host_id);

    xrr_npc_busy_remove(npc_id);

    CObject* obj = Level().Objects.net_Find(npc_id);
    if (obj)
    {
        CInventoryOwner* owner = smart_cast<CInventoryOwner*>(obj);
        if (owner)
        {
            owner->EnableTalk();
            owner->EnableTrade();
            Msg("[xrRazom] NPC_UNLOCK: re-enabled talk on id=%u", npc_id);
        }
    }
}

void xrr_host_force_unlock_npc(u32 npc_host_id)
{
    auto* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host()) return;

    xrr_npc_lock_release(npc_host_id);
    xrr_host_forget_trade_lock(static_cast<u16>(npc_host_id));
    xrr_enable_npc_talk(npc_host_id);

    xrr_send_npc_unlock(npc_host_id);
    Msg("[xrRazom] xrr_host_force_unlock_npc: NPC %u unlocked after peer drop", npc_host_id);
}

static void handle_npc_unlock(lua_State* /*L*/, XrrReader& rd, HSteamNetConnection sender)
{
    u32 npc_host_id = rd.r_u32();
    auto* mgr = XrrNetManager::get();
    if (!mgr) return;

    if (mgr->is_host())
    {
        xrr_npc_lock_release(npc_host_id);
        xrr_enable_npc_talk(npc_host_id);

        XrrWriter w;
        w.w_u32(npc_host_id);
        mgr->send_rpc_all_except(sender, XrrMsgType::NPC_UNLOCK, w.buf);
    }
    else
    {
        // Drop our own claim too, or xrr_talk_peer_request keeps refusing the NPC.
        xrr_enable_npc_talk(npc_host_id);
        xrr_peer_forget_lock(npc_host_id);
    }
}

// Trader sync handlers

void xrr_handle_trader_intent(u8 op, XrrReader& rd, HSteamNetConnection sender)
{
    u32 npc_host_id = rd.r_u32();
    XrrItemSnapshot snap;
    if (!snap.read(rd)) return;

    const u16 avatar = sender_avatar_id(XrrNetManager::get(), sender);
    if (op == XRR_INTENT_BUY)
        xrr_host_process_buy(npc_host_id, snap, sender, avatar);
    else
        xrr_host_process_sell(npc_host_id, snap, sender, avatar);
}

static void handle_npc_flags(XrrReader& rd)
{
    const u32 npc_host_id = rd.r_u32();
    const u8  flags       = rd.r_u8();
    auto* mgr = XrrNetManager::get();
    if (!mgr || mgr->is_host()) return;
    xrr_npc_flags_apply(static_cast<u16>(npc_host_id), flags);
}

// Dispatcher

bool xrr_dispatch_npc_trade_msg(lua_State* L, XrrMsgType type, XrrReader& rd,
                                HSteamNetConnection sender)
{
    switch (type)
    {
    case XrrMsgType::CONTAINER_OPEN:      handle_container_open(L, rd, sender); return true;
    case XrrMsgType::CONTAINER_READY:     xrr_receive_container_ready(L, rd); return true;
    case XrrMsgType::NPC_LOCK:            handle_npc_lock(L, rd, sender); return true;
    case XrrMsgType::NPC_LOCK_RESULT:     handle_npc_lock_result(L, rd); return true;
    case XrrMsgType::NPC_UNLOCK:          handle_npc_unlock(L, rd, sender); return true;
    case XrrMsgType::NPC_FLAGS:           handle_npc_flags(rd); return true;
    case XrrMsgType::NPC_INFO_PORTION:    XrrNpcInfoSync::handle(rd); return true;
    default: return false;
    }
}

bool xrr_dispatch_npc_trade_up(XrrMsgType type, XrrUp& c)
{
    return xrr_dispatch_npc_trade_msg(c.L, type, c.rd, c.conn);
}

bool xrr_dispatch_npc_trade_down(XrrMsgType type, XrrDown& c)
{
    return xrr_dispatch_npc_trade_msg(c.L, type, c.rd, c.conn);
}

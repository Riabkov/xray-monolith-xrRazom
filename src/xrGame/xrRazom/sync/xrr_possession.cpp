#include "stdafx.h"
#include "pch_script.h"
#include "xrr_possession.h"
#include "xrr_item_snapshot.h"
#include "xrr_item_se_data.h"
#include "xrr_container_sync.h"
#include "xrr_world_rows.h"
#include "../core/xrr_buf.h"
#include "xrr_entity_release.h"
#include "xrr_item_facts.h"
#include "xrr_item_facts_host.h"
#include "../core/xrr_engine_bridge.h"
#include "../core/xrr_id_space.h"
#include "../core/xrr_item_wire.h"
#include "../core/xrr_lifetime.h"
#include "../core/xrr_settings.h"
#include "../mirror/xrr_mirror_registry.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_net_rpc.h"
#include "../player/xrr_peer_data.h"
#include "../player/xrr_peer_db.h"
#include "../player/xrr_player_manager.h"
#include "../player/xrr_player_sync.h"
#include "ai_object_location.h"
#include "Level.h"
#include "../../xrEngine/xr_object_list.h"
#include "GameObject.h"
#include "entity_alive.h"
#include "Actor.h"
#include "Inventory_item.h"
#include "Missile.h"
#include "eatable_item.h"
#include <algorithm>
#include "InventoryOwner.h"
#include "Inventory.h"
#include "game_cl_base.h"
#include "xrMessages.h"
#include "ai_space.h"
#include "level_graph.h"
#include "game_graph.h"
#include "script_engine.h"
#include "../core/xrr_lua_call.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "alife_graph_registry.h"
#include "xrServer.h"
#include "xrServer_Objects_ALife.h"
#include "xrServer_Objects_ALife_Items.h"
#include "xrServer_Objects_ALife_Monsters.h"

void xrr_apply_item_refresh(CSE_Abstract* se, CInventoryItem* itm,
                            const XrrItemSnapshot& snap)
{
    if (CSE_ALifeInventoryItem* ii = se->cast_inventory_item())
    {
        ii->m_fCondition = snap.condition;
        ii->m_upgrades.clear();
        ii->m_upgrades.reserve(snap.upgrades.size());
        for (const xr_string& upgrade : snap.upgrades)
            ii->m_upgrades.push_back(shared_str(upgrade.c_str()));
        xrr_instance_record_from_bytes(snap.instance_record, ii->m_instance);
    }
    if (CSE_ALifeItemAmmo* ammo = se->cast_item_ammo())
        ammo->a_elapsed = static_cast<u16>(snap.ammo_count);
    else if (CSE_ALifeItemWeapon* wpn = se->cast_item_weapon())
    {
        snap.write_weapon_record(se);
        wpn->m_addon_flags.assign(snap.addon_state);
        wpn->m_cur_scope = snap.scope_index;
        // A live item resolves in apply_to below, with the new flags.
        if (!itm)
            xrr_queue_scope_section(se, snap.scope_section);
    }
    // The blob's apply raises xrr_on_item_data_applied, whose handler reads the live fields.
    if (itm)
        snap.apply_to(itm);
    snap.apply_se_data_to_cse(se->ID);
}

static bool host_transfer_item(XrrHost& host, u16 item_id, u16 new_parent,
                               const XrrItemSnapshot* refresh, u32 fact_exclude_conn)
{
    if (!g_pGameLevel) return false;

    CObject* obj = Level().Objects.net_Find(item_id);
    CInventoryItem* itm = obj ? smart_cast<CInventoryItem*>(obj) : nullptr;
    if (!itm || obj->getDestroy())
    {
        Msg("![xrRazom][possess] transfer: item %u not a live inventory item", item_id);
        return false;
    }

    CSE_Abstract* se_abs = xrr_server_entity(item_id);
    CSE_ALifeObject* se = se_abs ? smart_cast<CSE_ALifeObject*>(se_abs) : nullptr;
    if (!se)
    {
        Msg("![xrRazom][possess] transfer: item %u has no server entity", item_id);
        return false;
    }

    // SERVER entity, never H_Parent(): ID_Parent is rewritten synchronously, the
    // client parent a frame later, so two moves in one drain would read stale.
    const u16 cur_parent_id = se_abs->ID_Parent;

    if (cur_parent_id == new_parent)
    {
        Msg("![xrRazom][possess] transfer: item %u already parented to %u — no-op", item_id, new_parent);
        return false;
    }

    const bool from_avatar = cur_parent_id != u16(-1) && xrr_is_player_dummy(cur_parent_id);
    const bool to_avatar   = new_parent    != u16(-1) && xrr_is_player_dummy(new_parent);

    // Once in an avatar the holder authors the item and the host voices it no more, so a
    // host write still queued would be replaced by the taker's report without ever leaving.
    if (to_avatar)
        xrr_flush_parts_resync(item_id);

    // Refresh lands BEFORE the move becomes visible to anyone else.
    if (refresh)
        xrr_apply_item_refresh(se_abs, itm, *refresh);
    // Exempt from the check below: vanilla mints a thrown missile's fake non-savable.
    CMissile*  missile     = smart_cast<CMissile*>(obj);
    const bool thrown       = cur_parent_id == u16(-1) && missile
                              && missile->destroy_time() != 0xffffffff;
    const bool expected_pre = !from_avatar;
    const bool actual_pre   = !!se->m_flags.test(CSE_ALifeObject::flCanSave);
    if (actual_pre != expected_pre && !thrown)
        Msg("![xrRazom][possess] transfer %s(%u): flCanSave pre-state %d, expected %d — missed toggle upstream",
            se->s_name.c_str(), item_id, actual_pre ? 1 : 0, expected_pre ? 1 : 0);

    if (new_parent == u16(-1))
    {
        if (cur_parent_id == u16(-1))
        {
            Msg("![xrRazom][possess] transfer %u: already a world item — no-op", item_id);
            return false;
        }
        NET_Packet packet;
        CGameObject::u_EventGen(packet, GE_OWNERSHIP_REJECT, cur_parent_id);
        packet.w_u16(item_id);
        CGameObject::u_EventSend(packet);

        // The reject's detach copied the holder's entity, whose vertices nothing refreshes
        // for an avatar: the record takes the live holder's.
        CSE_ALifeDynamicObject* dyn = smart_cast<CSE_ALifeDynamicObject*>(se_abs);
        CGameObject* holder = smart_cast<CGameObject*>(Level().Objects.net_Find(cur_parent_id));
        if (dyn && holder)
        {
            const u32 lvid = holder->ai_location().level_vertex_id();
            const u16 gvid = holder->ai_location().game_vertex_id();
            dyn->o_Position = holder->Position();
            if (ai().level_graph().valid_vertex_id(lvid)) dyn->m_tNodeID  = lvid;
            if (ai().game_graph().valid_vertex_id(gvid))  dyn->m_tGraphID = gvid;
        }
    }
    else
    {
        CObject* dst = Level().Objects.net_Find(new_parent);
        if (!dst || dst->getDestroy())
        {
            Msg("![xrRazom][possess] transfer %u: destination %u not live", item_id, new_parent);
            return false;
        }
        if (cur_parent_id != u16(-1))
        {
            // Between SELL and BUY the item is free-standing and the taken seam
            // fires; a peer that already predicted the move is spared it.
            if (fact_exclude_conn)
                xrr_suppress_world_item(item_id, fact_exclude_conn);

            NET_Packet packet;
            CGameObject::u_EventGen(packet, GE_TRADE_SELL, cur_parent_id);
            packet.w_u16(item_id);
            CGameObject::u_EventSend(packet);

            CGameObject::u_EventGen(packet, GE_TRADE_BUY, new_parent);
            packet.w_u16(item_id);
            CGameObject::u_EventSend(packet);
        }
        else
        {
            Game().SendPickUpEvent(new_parent, item_id);
        }
    }

    se->m_flags.set(CSE_ALifeObject::flCanSave, to_avatar ? FALSE : TRUE);

    // Recorded now, not on the peer's ITEM_INTENT: a disconnect in between would
    // leave a stale entry for the rejoin to restore.
    auto peer_nick_of_avatar = [&](u16 avatar_id) -> xr_string
    {
        const u64 netid = host.net.dummies().peer_netid(avatar_id);
        return netid ? host.net.get_player_manager()->peer_nickname(netid) : xr_string();
    };

    if (to_avatar)
    {
        const xr_string nick = peer_nick_of_avatar(new_parent);
        if (!nick.empty())
            host.net.peer_db().on_item_add(nick.c_str(), item_id,
                xrr_peer_item_from_snapshot(item_id, XrrItemSnapshot::from_item(itm),
                                            static_cast<u8>(std::min(itm->CurrSlot(), u16(0xFE))),
                                            static_cast<u8>(itm->CurrPlace())));
    }
    if (from_avatar)
    {
        const xr_string nick = peer_nick_of_avatar(cur_parent_id);
        if (!nick.empty())
            host.net.peer_db().on_item_remove(nick.c_str(), item_id);
    }

    Msg("[xrRazom][possess] transfer %s(%u): parent %u -> %u%s flCanSave=%d",
        se->s_name.c_str(), item_id, cur_parent_id, new_parent,
        refresh ? " (refreshed)" : "", to_avatar ? 0 : 1);
    return true;
}

bool xrr_transfer_item(u16 item_id, u16 new_parent, const XrrItemSnapshot* refresh,
                       u32 fact_exclude_conn)
{
    XrrHost* host = xrr_host();
    if (!host) return false;
    return host_transfer_item(*host, item_id, new_parent, refresh, fact_exclude_conn);
}

bool xrr_engine_throws_drop(u16 holder_id)
{
    return holder_id != u16(-1) && smart_cast<CActor*>(xrr_live_object(holder_id)) != nullptr;
}

bool xrr_peer_take_item(u16 item_id, u16 avatar_id, u32 fact_exclude_conn)
{
    // A reparent fires no engine take callback: item-keyed host bookkeeping
    // hears of it only through xrr_on_peer_item_take.
    CObject* live = Level().Objects.net_Find(item_id);
    CInventoryItem* itm = live ? smart_cast<CInventoryItem*>(live) : nullptr;
    XrrItemSnapshot after;
    u16 baked = 0;
    if (itm)
    {
        const XrrItemSnapshot before = XrrItemSnapshot::from_item(itm, /*with_se_data=*/false);
        lua_State* L = ai().script_engine().lua();
        lua_pushnumber(L, avatar_id);
        lua_pushnumber(L, item_id);
        if (!xrr_lua_call_safe(L, "xrr_host_on_peer_item_take", 2))
            Msg("![xrRazom][possess] take: xrr_host_on_peer_item_take missing — "
                "%s(%u) taken with no take callback", live->cNameSect().c_str(), item_id);
        if (!live->getDestroy())
        {
            after = XrrItemSnapshot::from_item(itm, /*with_se_data=*/false);
            baked = xrr_inv_fields_diff(before, after);
            if (baked)
                xrr_broadcast_item_state(item_id, baked);
        }
    }
    return xrr_transfer_item(item_id, avatar_id, baked ? &after : nullptr, fact_exclude_conn);
}

// The peer-side move verb: the peer's in-process xrServer runs the same events
// as the host's.

// CActor::OnItemDrop runs from the client event queue, which CLevel::OnFrame
// drains this frame or the next, so the mark outlives the call by frames, not ms.
static xr_map<u16, u32> s_verb_moved_own;   // item id → mark frame
static constexpr u32 VERB_MOVED_OWN_FRAMES = 3;

static bool s_verb_applying = false;

static constexpr u32 XRR_INTENT_INFLIGHT_TTL_MS = 5000;

bool xrr_verb_is_moving_own_item(u16 item_id)
{
    auto it = s_verb_moved_own.find(item_id);
    if (it == s_verb_moved_own.end()) return false;
    if (Device.dwFrame - it->second <= VERB_MOVED_OWN_FRAMES) return true;
    s_verb_moved_own.erase(it);
    return false;
}

bool xrr_verb_applying()
{
    return s_verb_applying;
}

// A drop never expires: every arm of the host's drop handler answers, and the level's
// end clears what is left. queued: the drop is not on the wire yet.
struct IntentInflight
{
    u32  since;
    bool drop;
    bool queued;
};

struct PeerPossessionLevelState
{
    xr_map<u16, IntentInflight> intent_inflight;
};
static XrrPerLevel<PeerPossessionLevelState> s_peer_level;

void xrr_intent_mark_inflight(u16 item_id)
{
    s_peer_level->intent_inflight[item_id] = { Device.dwTimeGlobal, false, false };
}

void xrr_intent_queue_drop(u16 item_id)
{
    s_peer_level->intent_inflight[item_id] = { Device.dwTimeGlobal, true, true };
}

bool xrr_intent_drop_pending(u16 item_id)
{
    const auto& inflight = s_peer_level->intent_inflight;
    auto it = inflight.find(item_id);
    return it != inflight.end() && it->second.drop;
}

xr_vector<u16> xrr_intent_queued_drops()
{
    xr_vector<u16> queued;
    for (const auto& entry : s_peer_level->intent_inflight)
        if (entry.second.queued) queued.push_back(entry.first);
    return queued;
}

void xrr_intent_mark_drop_sent(u16 item_id)
{
    auto it = s_peer_level->intent_inflight.find(item_id);
    if (it != s_peer_level->intent_inflight.end()) it->second.queued = false;
}

bool xrr_intent_drop_sent(u16 item_id)
{
    const auto& inflight = s_peer_level->intent_inflight;
    auto it = inflight.find(item_id);
    return it != inflight.end() && it->second.drop && !it->second.queued;
}

bool xrr_intent_inflight(u16 item_id)
{
    xr_map<u16, IntentInflight>& inflight = s_peer_level->intent_inflight;
    auto it = inflight.find(item_id);
    if (it == inflight.end()) return false;
    if (!it->second.drop && Device.dwTimeGlobal - it->second.since >= XRR_INTENT_INFLIGHT_TTL_MS)
    {
        inflight.erase(it);
        return false;
    }
    return true;
}

void xrr_intent_clear_inflight(u16 item_id)
{
    s_peer_level->intent_inflight.erase(item_id);
}

namespace
{
    void send_item_event(u16 type, u16 target, u16 item)
    {
        NET_Packet packet;
        CGameObject::u_EventGen(packet, type, target);
        packet.w_u16(item);
        CGameObject::u_EventSend(packet);
    }
}

XrrMoveResult xrr_move_item(u32 item32, u32 dest32, const Fvector* world_pos,
                            u32 world_lvid, u16 world_gvid, bool host_stated)
{
    if (!xrr_peer()) return XrrMoveResult::Refused;
    if (!g_pGameLevel || !Level().Server) return XrrMoveResult::Refused;
    if (item32 > 0xFFFFu)
    {
        Msg("![xrRazom][possess] move: host id %u out of range", item32);
        return XrrMoveResult::Refused;
    }

    const bool to_world = (dest32 == 0xFFFFu);
    // The host rewrites a gift's destination per recipient: we cannot resolve our
    // own avatar's host id.
    const bool to_self  = (dest32 == XRR_ITEM_DEST_SELF);
    if (to_world && !world_pos)
    {
        Msg("![xrRazom][possess] move %u: world destination needs a position", item32);
        return XrrMoveResult::Refused;
    }

    const u16 item_id = static_cast<u16>(item32);

    CSE_Abstract* se_abs = xrr_server_entity(item_id);
    CSE_ALifeObject* se  = se_abs ? smart_cast<CSE_ALifeObject*>(se_abs) : nullptr;
    if (!se)
    {
        Msg("![xrRazom][possess] move: %u has no server entity", item_id);
        return XrrMoveResult::Refused;
    }
    if (!smart_cast<CSE_ALifeItem*>(se_abs))
    {
        Msg("![xrRazom][possess] move: %u is %s, not an item — refused",
            item_id, se_abs->s_name.c_str());
        return XrrMoveResult::Refused;
    }

    // SERVER entity, never H_Parent(): the client parent lags a frame.
    const u16 cur_parent = se_abs->ID_Parent;

    // Never touch our own actor's items. Every machine's actor is id 0 locally;
    // the host's own avatar rides the wire under a minted stand-in id.
    CObject* me = Level().CurrentEntity();
    if (!me)
    {
        Msg("![xrRazom][possess] move %u: no local actor — refused (own-actor items can't be told apart)",
            item32);
        return XrrMoveResult::Refused;
    }
    const u16 my_id = static_cast<u16>(me->ID());
    if (cur_parent == my_id && !to_self && !host_stated)
    {
        Msg("![xrRazom][possess] move: local %u is held by THIS peer's own actor — refused "
            "(the peer owns its own inventory; ITEM_INTENT reports it)", item_id);
        return XrrMoveResult::Refused;
    }

    u16 dest_id = u16(-1);
    if (to_self)
    {
        dest_id = my_id;
    }
    else if (!to_world)
    {
        if (dest32 > 0xFFFFu)
        {
            Msg("![xrRazom][possess] move %u: destination id %u out of range",
                item32, dest32);
            return XrrMoveResult::Refused;
        }
        dest_id = static_cast<u16>(dest32);

        if (dest_id == my_id)
        {
            Msg("![xrRazom][possess] move %u: destination %u resolved to THIS peer's own actor "
                "— refused (the peer owns its own inventory)", item32, dest32);
            return XrrMoveResult::Refused;
        }
    }

    const u16 want_parent = to_world ? u16(-1) : dest_id;
    if (cur_parent == want_parent)
    {
        // Ahead of any look at the local copy: a re-parent landing while the
        // copy's spawn is in flight is already true.
        static u32 s_noop_lines = 0;
        if (xrr_log_budget(s_noop_lines))
            Msg("[xrRazom][possess] move: local %u already parented to %u — no-op",
                item_id, want_parent);
        return XrrMoveResult::NoOp;
    }

    // Online-ness from m_bOnline, never from whether a CObject exists. Every item
    // is a dynamic object and an inventory item, so these casts cannot fail.
    CSE_ALifeDynamicObject* dyn   = smart_cast<CSE_ALifeDynamicObject*>(se_abs);
    CSE_ALifeInventoryItem* se_ii = smart_cast<CSE_ALifeInventoryItem*>(se_abs);
    CObject*                obj   = Level().Objects.net_Find(item_id);
    const bool copy_online = dyn->m_bOnline;

    if (obj && obj->getDestroy())
    {
        Msg("![xrRazom][possess] move: local %u is mid-destroy (CSE parent %u, asked for %u) — "
            "refused; the host does not move what it has destroyed, so this is a divergence",
            item_id, cur_parent, want_parent);
        return XrrMoveResult::Refused;
    }
    if (copy_online && !obj)
    {
        static u32 s_inflight_lines = 0;
        if (xrr_log_budget(s_inflight_lines))
            Msg("[xrRazom][possess] move: local %u online with no object yet (CSE parent %u) — "
                "in flight, deferred", item_id, cur_parent);
        return XrrMoveResult::InFlight;
    }

    CInventoryItem* itm = copy_online ? smart_cast<CInventoryItem*>(obj) : nullptr;
    if (copy_online)
    {
        if (!itm)
        {
            Msg("![xrRazom][possess] move: %u is not a live inventory item", item_id);
            return XrrMoveResult::Refused;
        }
        // Self-consistency only: a caller that knows the section checks it itself.
        if (xr_strcmp(se_abs->s_name.c_str(), itm->object().cNameSect().c_str()) != 0)
        {
            Msg("![xrRazom][possess] move: local %u CSE says %s but the object says %s — id "
                "diverged, refused", item_id, se_abs->s_name.c_str(),
                itm->object().cNameSect().c_str());
            return XrrMoveResult::Refused;
        }
    }

    CObject*                dst       = nullptr;
    CSE_ALifeDynamicObject* dst_dyn   = nullptr;
    bool                    dest_live = false;
    if (!to_world)
    {
        dst       = xrr_live_object(dest_id);
        dest_live = dst != nullptr;
        dst_dyn   = smart_cast<CSE_ALifeDynamicObject*>(xrr_server_entity(dest_id));

        if (!dest_live && dst_dyn && dst_dyn->m_bOnline)
        {
            static u32 s_dest_inflight_lines = 0;
            if (xrr_log_budget(s_dest_inflight_lines))
                Msg("[xrRazom][possess] move %u: destination %u online with no object yet — "
                    "in flight, deferred", item32, dest_id);
            return XrrMoveResult::InFlight;
        }
        if (!dest_live && (!dst_dyn || dst_dyn->m_bOnline))
        {
            Msg("![xrRazom][possess] move %u: destination %u is neither live nor "
                "an offline a-life holder here — refused (the peer never met this holder)",
                item32, dest_id);
            return XrrMoveResult::Refused;
        }
        if (!copy_online && !dst_dyn)
        {
            Msg("![xrRazom][possess] move %u: destination %u is not an a-life object — refused, "
                "the registry attach has nothing to file under", item32, dest_id);
            return XrrMoveResult::Refused;
        }
        // Vanilla's remove_online drops client-only children (an NPC's bolt): one has
        // no simulator, so it can never be filed under an offline holder.
        if (!dest_live && !se_abs->m_bALifeControl)
        {
            Msg("![xrRazom][possess] move %u (%s): client-only item cannot go to offline "
                "holder %u — refused", item32, se_abs->s_name.c_str(), dest_id);
            return XrrMoveResult::Refused;
        }

        // A refused take is destructive on a peer (the engine answers with its own
        // GE_OWNERSHIP_REJECT), so the predicate runs up-front.
        if (dest_live && copy_online)
        {
            if (CInventoryOwner* dst_io = smart_cast<CInventoryOwner*>(dst))
            {
                if (!dst_io->inventory().CanTakeItem(itm))
                {
                    Msg("![xrRazom][possess] move %u (%s): destination %u would refuse the take "
                        "(CanTakeItem) — refused up-front, nothing changed",
                        item32, se_abs->s_name.c_str(), dest_id);
                    return XrrMoveResult::Refused;
                }
            }
        }
    }

    CSE_ALifeDynamicObject* src_dyn = (cur_parent != u16(-1))
        ? smart_cast<CSE_ALifeDynamicObject*>(xrr_server_entity(cur_parent))
        : nullptr;
    if (!copy_online && cur_parent != u16(-1))
    {
        if (!src_dyn)
        {
            Msg("![xrRazom][possess] move %s(local %u): offline holder %u has no CSE to detach "
                "from — refused", se_abs->s_name.c_str(), item_id, cur_parent);
            return XrrMoveResult::Refused;
        }
        // CSE_ALifeDynamicObject::detach asserts membership, live in Release.
        if (std::find(src_dyn->children.begin(), src_dyn->children.end(), item_id)
            == src_dyn->children.end())
        {
            Msg("![xrRazom][possess] move %s(local %u): offline holder %u does not list it "
                "among its children — refused", se_abs->s_name.c_str(), item_id, cur_parent);
            return XrrMoveResult::Refused;
        }
    }
    // The registry attach asserts the item is not yet a child.
    if (!to_world && dst_dyn && (!copy_online || !dest_live)
        && std::find(dst_dyn->children.begin(), dst_dyn->children.end(), item_id)
           != dst_dyn->children.end())
    {
        Msg("![xrRazom][possess] move %s(local %u): holder %u already lists it among its "
            "children — refused", se_abs->s_name.c_str(), item_id, dest_id);
        return XrrMoveResult::Refused;
    }

    const u16 dest_gvid = (world_gvid != u16(-1)) ? world_gvid : dyn->m_tGraphID;
    const bool thrown   = to_world && copy_online && xrr_engine_throws_drop(cur_parent);

    // Unmarked, the drop bridge would ask the host to drop what it just gave away.
    const bool own_source = (cur_parent == my_id);
    if (own_source) s_verb_moved_own[item_id] = Device.dwFrame;

    // The ground→owner arm's SendPickUpEvent is itself a routed seam.
    s_verb_applying = true;

    if (cur_parent != u16(-1))
    {
        if (!copy_online)
        {
            // Copies the holder's coordinates onto the item; a world-bound one is
            // re-placed below.
            dyn->alife().graph().detach(*src_dyn, se_ii,
                                        to_world ? dest_gvid : src_dyn->m_tGraphID, true);
        }
        else if (dest_live)
        {
            // Stands in for CScriptGameObject::TransferItem's container mark:
            // without it, item_money's post-take OnItemDrop reads as a ground drop.
            if (to_self)
                xrr_suppress_if_container(cur_parent, my_id, item_id);

            // GE_OWNERSHIP_TAKE only works on a free-standing item.
            send_item_event(GE_TRADE_SELL, cur_parent, item_id);
        }
        else
            send_item_event(GE_OWNERSHIP_REJECT, cur_parent, item_id);
    }
    // An engine detach can be refused; the verify below reports it.
    const bool detached = (se_abs->ID_Parent == u16(-1));
    if (detached)
    {
        // switch_offline turns a free-standing online item into a CSE the
        // registry can file, keeping the id.
        if (copy_online && !to_world && !dest_live)
            dyn->switch_offline();

        if (to_world)
        {
            if (copy_online && !thrown)
            {
                NET_Packet packet;
                CGameObject::u_EventGen(packet, GE_CHANGE_POS, item_id);
                packet.w_vec3(*world_pos);
                CGameObject::u_EventSend(packet);
            }
            dyn->o_Position = *world_pos;
            if (world_lvid != u32(-1)) dyn->m_tNodeID = world_lvid;
            dyn->m_tGraphID = dest_gvid;
        }
        else if (copy_online && dest_live)
        {
            if (cur_parent != u16(-1))
                send_item_event(GE_TRADE_BUY, dest_id, item_id);
            else
                Game().SendPickUpEvent(dest_id, item_id);
        }
        else
        {
            // attach's remove() expects the bucket entry detach / add_offline left.
            dyn->alife().graph().attach(*dst_dyn, se_ii, dyn->m_tGraphID, true);

            if (dest_live)
                alife_add_online_child(dst_dyn, dyn);
        }
    }

    s_verb_applying = false;

    // The events ran synchronously in our own xrServer, so ID_Parent already
    // reflects every server-side refusal.
    if (se_abs->ID_Parent != want_parent)
    {
        // Still ours: a genuine drop in the window must still reach the host.
        if (own_source) s_verb_moved_own.erase(item_id);
        Msg("![xrRazom][possess] move %s(local %u): asked for parent %u, server left it at %u — "
            "the move did NOT land", se_abs->s_name.c_str(), item_id, want_parent,
            se_abs->ID_Parent);
        return XrrMoveResult::Refused;
    }

    // Saved wherever it lands: at the host's id, every re-sync links it rather than
    // duplicating it. An unsaved holder keeps its whole subtree out anyway.
    se->m_flags.set(CSE_ALifeObject::flCanSave, TRUE);
    xrr_world_rows_drop_kept_data(item_id);

    Msg("[xrRazom][possess] move %s(%u): parent %u -> %u%s%s%s",
        se_abs->s_name.c_str(), item_id, cur_parent, want_parent,
        thrown ? " (world, thrown)" : to_world ? " (world)" : "",
        to_self  ? " (self)"  : "",
        copy_online ? "" : " [from CSE]");
    return XrrMoveResult::Applied;
}

namespace
{
    // Synchronous on the main tick: nothing can take the id between the two.
    void consume_leased_id_for_spawn(u64 owner, u16 id)
    {
        Level().Server->FreeID(id, 0);
        xrr::idspace::host_lease_consume(owner, id);
    }
}

static CSE_Abstract* host_promote_leased_id(XrrHost&, u16 id, const XrrItemSnapshot& snap,
                                            const Fvector& pos, u32 lvid, u16 gvid,
                                            u16 parent_id)
{
    if (!g_pGameLevel || !Level().Server) return nullptr;

    CALifeSimulator* alife = const_cast<CALifeSimulator*>(ai().get_alife());
    if (!alife) return nullptr;

    const u64 owner = xrr::idspace::host_lease_owner_of(id);
    if (!owner)
    {
        // Never leased, yet the peer keys every later intent by it: adopt it if
        // free. A fresh mint instead of a taken id is how items dupe.
        if (Level().Server->xrr_id_is_free(id))
        {
            Msg("![xrRazom][possess] promote: id %u (%s) in no lease record but free — adopted",
                id, snap.section.c_str());
            return xrr_spawn_item_with_snapshot(alife, snap, pos, lvid, gvid, parent_id, id);
        }
        Msg("![xrRazom][possess] promote: id %u (%s) in no lease record and TAKEN on host — "
            "not promoted; the peer keeps its copy", id, snap.section.c_str());
        return nullptr;
    }

    consume_leased_id_for_spawn(owner, id);

    CSE_Abstract* se = xrr_spawn_item_with_snapshot(alife, snap, pos, lvid, gvid, parent_id, id);
    if (!se)
    {
        Msg("![xrRazom][possess] promote: spawn(%s) at id %u FAILED — id leaked from lease of %llu",
            snap.section.c_str(), id, owner);
        return nullptr;
    }
    Msg("[xrRazom][possess] promoted leased id %u (%s) of peer %llu into a world entity",
        id, snap.section.c_str(), owner);
    return se;
}

CSE_Abstract* xrr_promote_leased_id(u16 id, const XrrItemSnapshot& snap,
                                    const Fvector& pos, u32 lvid, u16 gvid,
                                    u16 parent_id)
{
    XrrHost* host = xrr_host();
    if (!host) return nullptr;
    return host_promote_leased_id(*host, id, snap, pos, lvid, gvid, parent_id);
}

namespace
{
    xr_map<xr_string, u32> s_contended;   // channel → count
    u32                    s_contended_total{ 0 };

    u32 s_gear_taken_at_ready{ 0 };
    u32 s_gear_taken_at_load { 0 };
    u32 s_gear_probed_at_load{ 0 };
    u32 s_materialize_lost   { 0 };

    u32 s_promote_made     { 0 };
    u32 s_promote_elsewhere{ 0 };   // another channel already made the entity
    u32 s_promote_bundle   { 0 };   // a join-bundle reservation not yet spawned
    u32 s_promote_id_taken { 0 };   // neither leased nor free: identity lost
    u32 s_promote_failed   { 0 };
}

void xrr_describe_id_occupant(u16 id, char* out, size_t cap)
{
    const CALifeSimulator* alife = ai().get_alife();
    const bool registered = alife && alife->objects().object(id, true);
    CSE_Abstract* occ = xrr_server_entity(id);
    if (!occ)
    {
        xr_strcpy(out, cap, "reserved, NO entity (runtime mint or lease pool)");
        return;
    }
    xr_sprintf(out, cap, "%s spawn_id=%d parent=%u%s",
               occ->s_name.c_str(),
               occ->m_tSpawnID == ALife::_SPAWN_ID(-1) ? -1 : int(occ->m_tSpawnID),
               occ->ID_Parent, registered ? "" : " (unregistered)");
}

void xrr_note_possession_contended(const char* channel, u16 item_id, pcstr section,
                                   u16 want_parent, u16 have_parent)
{
    ++s_contended_total;
    ++s_contended[channel ? channel : "?"];
    Msg("![xrRazom][possess] CONTENDED %s: %s(%u) expected parent %u, has %u — intent dropped "
        "(loser #%u this session)", channel ? channel : "?",
        section && *section ? section : "?", item_id, want_parent, have_parent,
        s_contended_total);
}

void xrr_dump_possession_telemetry(const char* tag)
{
    Msg("[xrRazom][possess] contention telemetry (%s): %u contended intents",
        tag, s_contended_total);
    for (const auto& kv : s_contended)
        Msg("[xrRazom][possess]   %-16s %u", kv.first.c_str(), kv.second);
    s_contended.clear();
    s_contended_total = 0;

    // taken_at_ready climbing past taken_at_load = the host's level-start mints
    // collide; the two matching = save-resident occupants no earlier reserve avoids.
    Msg("[xrRazom][possess] gear-id census (%s): reserved_at_load=%u taken_at_load=%u "
        "taken_at_ready=%u not_materialised=%u",
        tag, s_gear_probed_at_load, s_gear_taken_at_load,
        s_gear_taken_at_ready, s_materialize_lost);
    s_gear_taken_at_ready = s_gear_taken_at_load = 0;
    s_gear_probed_at_load = s_materialize_lost = 0;

    // id_taken must stay at 0.
    Msg("[xrRazom][possess] avatar-promote census (%s): made=%u already_owned=%u "
        "join_bundle=%u id_taken=%u failed=%u",
        tag, s_promote_made, s_promote_elsewhere, s_promote_bundle,
        s_promote_id_taken, s_promote_failed);
    s_promote_made = s_promote_elsewhere = s_promote_bundle = 0;
    s_promote_id_taken = s_promote_failed = 0;
}

// Avatar real inventory

namespace
{
    // Long enough for a 600-item spawn burst to drain, short enough that a truly
    // missing weapon still reaches the fallback.
    constexpr u32 GEAR_INFLIGHT_MS = 3000;
    // Not declared, nor the materialize and settle queues: both the objects and the
    // session step clear them.
    xr_map<u16, u32> s_gear_inflight;

    // switch_online only queues the avatar's client object; its inventory waits.
    struct PendingMaterialize { u64 netid; u16 avatar_id; };
    xr_vector<PendingMaterialize> s_pending_materialize;

    XrrItemSnapshot snapshot_of(const PeerInventoryItem& it)
    {
        XrrItemSnapshot snap;
        snap.section        = it.section;
        snap.condition      = it.condition;
        snap.ammo_count     = it.count;
        snap.ammo_elapsed   = it.ammo_elapsed;
        snap.ammo_type      = it.ammo_type;
        snap.remaining_uses = it.remaining_uses;
        snap.addon_state    = it.addon_state;
        snap.scope_index    = it.scope_index;
        snap.scope_section  = it.scope_section;
        snap.gl_grenades    = it.gl_grenades;
        snap.fire_mode      = it.fire_mode;
        snap.gl_mode        = it.gl_mode;
        snap.upgrades.reserve(it.upgrades.size());
        for (const auto& upg : it.upgrades)
            snap.upgrades.emplace_back(upg);
        snap.se_data_blob   = it.se_data_blob;
        snap.instance_record = it.instance_record;
        return snap;
    }

    // SERVER entity, not H_Parent(): the CObject keeps its parent a frame longer,
    // and a peer's DROP lands in the same dispatch drain as the REMOVE behind it.
    CInventoryItem* avatar_held_item(u16 avatar_id, u16 item_id)
    {
        if (!g_pGameLevel || avatar_id == u16(-1)) return nullptr;
        CSE_Abstract* se = xrr_server_entity(item_id);
        if (!se || se->ID_Parent != avatar_id) return nullptr;
        CObject* obj = Level().Objects.net_Find(item_id);
        if (!obj || obj->getDestroy()) return nullptr;
        return smart_cast<CInventoryItem*>(obj);
    }

    bool avatar_client_holds(u16 avatar_id, CInventoryItem* itm)
    {
        CObject* parent = itm->object().H_Parent();
        return parent && parent->ID() == avatar_id;
    }

    void release_avatar_item(u16 avatar_id, CInventoryItem* itm, u16 item_id, u8 reason)
    {
        static const char* kReason[] = { "consumed", "depleted", "transferred" };
        Msg("[xrRazom][possess] avatar %u drops %s(%u) — %s", avatar_id,
            itm->object().cNameSect().c_str(), item_id,
            reason < 3 ? kReason[reason] : "?");
        xrr_release_entity(item_id);
    }

    // The deadline only names a divergence (an avatar that refused the take never
    // parents the object); it is not a timeout to lean on.
    struct PendingAvatarDrop { u16 avatar_id; u16 item_id; u8 reason; u32 deadline_frame; };
    // Not declared: the objects and session steps clear it with the three queues they share.
    xr_vector<PendingAvatarDrop> s_pending_avatar_drops;
    constexpr u32 AVATAR_DROP_WAIT_FRAMES = 4;

    void defer_avatar_drop(u16 avatar_id, u16 item_id, u8 reason)
    {
        for (const PendingAvatarDrop& drop : s_pending_avatar_drops)
            if (drop.item_id == item_id) return;
        s_pending_avatar_drops.push_back(
            { avatar_id, item_id, reason, Device.dwFrame + AVATAR_DROP_WAIT_FRAMES });
    }

    void drain_avatar_drops()
    {
        if (s_pending_avatar_drops.empty()) return;

        auto done = std::remove_if(s_pending_avatar_drops.begin(), s_pending_avatar_drops.end(),
            [](const PendingAvatarDrop& drop)
            {
                CInventoryItem* itm = avatar_held_item(drop.avatar_id, drop.item_id);
                if (!itm) return true;   // re-homed or destroyed by another channel
                if (!avatar_client_holds(drop.avatar_id, itm))
                {
                    if (Device.dwFrame < drop.deadline_frame) return false;
                    Msg("![xrRazom][possess] avatar %u never took %s(%u) on the client — "
                        "releasing against a parent it does not have",
                        drop.avatar_id, itm->object().cNameSect().c_str(), drop.item_id);
                }
                release_avatar_item(drop.avatar_id, itm, drop.item_id, drop.reason);
                return true;
            });
        s_pending_avatar_drops.erase(done, s_pending_avatar_drops.end());
    }

    PeerPlayerData* peer_data_of(XrrHost& host, u64 netid)
    {
        return host.net.peer_db().find(host.net.get_player_manager()->peer_nickname(netid).c_str());
    }

    struct GearRetake { u32 reserved{ 0 }; u32 held{ 0 }; u32 taken{ 0 }; };

    // No avatar test: every caller but the serve runs with the peer's avatar gone,
    // and the serve checks it itself.
    GearRetake retake_recorded_gear_ids(PeerPlayerData& pd, pcstr seam)
    {
        GearRetake retake;
        xrServer& srv = *Level().Server;
        for (const auto& kv : pd.inventory)
        {
            if (kv.first > 0xFFFFu) continue;
            const u16 id = static_cast<u16>(kv.first);
            if (pd.reserved.count(id))
            {
                ++retake.held;
                continue;
            }
            // A reservation here would squat an id the peer's new lease may hold.
            if (pd.bolts_await_report && xrr_section_is_bolt(kv.second.section.c_str()))
                continue;
            // PerformIDgen on a taken id is an R_ASSERT CTD.
            if (!srv.xrr_id_is_free(id))
            {
                if (++retake.taken <= 8)
                {
                    char who[192];
                    xrr_describe_id_occupant(id, who, sizeof(who));
                    Msg("![xrRazom][possess] gear id %u (%s) already taken %s — occupant %s",
                        id, kv.second.section.c_str(), seam, who);
                }
                continue;
            }
            srv.PerformIDgen(id);
            pd.reserved.insert(id);
            ++retake.reserved;
        }
        return retake;
    }

    // Safe to FreeID: the materialise erases a mark before it becomes an entity.
    u32 free_orphan_gear_marks(PeerPlayerData& pd)
    {
        u32 freed = 0;
        for (auto it = pd.reserved.begin(); it != pd.reserved.end(); )
        {
            if (pd.inventory.count(static_cast<u32>(*it)))
            {
                ++it;
                continue;
            }
            Level().Server->FreeID(*it, 0);
            it = pd.reserved.erase(it);
            ++freed;
        }
        return freed;
    }
}

static u32 s_untracked_lines = 0;
static constexpr u32 XRR_UNTRACKED_MAX_LINES = 8;

u32 xrr_serve_peer_gear_ids(u64 netid, PeerPlayerData& pd)
{
    XrrHost* host = xrr_host();
    if (!host) return 0;
    if (!g_pGameLevel || !Level().Server) return 0;

    const u16 avatar_id = host->net.dummies().avatar_id(netid);

    // Served to the peer, the record is its inventory again, bolts included.
    pd.bolts_await_report = false;

    // Before any mint, so a fresh mint cannot take a later entry's still-free id.
    const GearRetake retake = retake_recorded_gear_ids(pd, "at world-create");

    std::unordered_map<u32, PeerInventoryItem> served;
    served.reserve(pd.inventory.size());
    xr_vector<u32> unserved;
    u32 kept = 0, minted = 0;

    for (auto& kv : pd.inventory)
    {
        const u16 id = kv.first <= 0xFFFFu ? static_cast<u16>(kv.first) : u16(-1);
        if (id != u16(-1) &&
            (pd.reserved.count(id) || xrr_avatar_holds_item(avatar_id, id, kv.second.section.c_str())))
        {
            kv.second.peer_item_id = kv.first;
            served.emplace(kv.first, std::move(kv.second));
            ++kept;
        }
        else
            unserved.push_back(kv.first);
    }

    u32 rekey_lines = 0;
    for (u32 key : unserved)
    {
        PeerInventoryItem& item = pd.inventory.find(key)->second;
        const u16 id = xrr::idspace::host_mint_possession_id();
        if (id == u16(-1))
        {
            Msg("![xrRazom][possess] gear serve: generator gave no id for %s — entry dropped",
                item.section.c_str());
            continue;
        }
        if (key <= 0xFFFFu && ++rekey_lines <= 8)
            Msg("![xrRazom][possess] gear serve: recorded id %u (%s) re-keyed to %u",
                key, item.section.c_str(), id);
        item.peer_item_id = id;
        pd.reserved.insert(id);
        served.emplace(static_cast<u32>(id), std::move(item));
        ++minted;
    }

    pd.inventory.swap(served);
    free_orphan_gear_marks(pd);

    Msg("[xrRazom][possess] gear serve: %u served (%u newly marked), %u minted for '%s'",
        kept, retake.reserved, minted, pd.nickname.c_str());
    return static_cast<u32>(pd.inventory.size());
}

u32 xrr_reserve_recorded_gear_ids(u64 netid)
{
    XrrHost* host = xrr_host();
    if (!host) return 0;
    if (!g_pGameLevel || !Level().Server) return 0;

    PeerPlayerData* pd = peer_data_of(*host, netid);
    if (!pd || pd->inventory.empty()) return 0;

    const GearRetake retake = retake_recorded_gear_ids(*pd, "at CLIENT_READY");
    s_gear_taken_at_ready += retake.taken;
    Msg("[xrRazom][possess] re-reserved %u recorded gear id(s) for peer %llu before the lease "
        "grant (%u already reserved, %u already taken by the reloaded world)",
        retake.reserved, netid, retake.held, retake.taken);
    return retake.reserved;
}

// Needs the avatar online; an id the loaded world owns stays PeerDb-only.
static u32 host_materialize_avatar_inventory(XrrHost& host, u64 netid, u16 avatar_id,
                                             PeerPlayerData& pd)
{
    if (!g_pGameLevel || !Level().Server) return 0;

    CALifeSimulator* alife = const_cast<CALifeSimulator*>(ai().get_alife());
    if (!alife) return 0;

    if (pd.inventory.empty())
    {
        free_orphan_gear_marks(pd);
        return 0;
    }

    CObject* avatar = Level().Objects.net_Find(avatar_id);
    CGameObject* av_go = avatar ? smart_cast<CGameObject*>(avatar) : nullptr;
    if (!av_go)
    {
        Msg("![xrRazom][possess] materialize: avatar %u not online — peer '%s' keeps a cosmetic avatar",
            avatar_id, pd.nickname.c_str());
        return 0;
    }

    const Fvector& pos  = av_go->Position();
    const u32      lvid = av_go->ai_location().level_vertex_id();
    const u16      gvid = av_go->ai_location().game_vertex_id();

    // The owner already holds every item here, with state newer than this record.
    const HSteamNetConnection owner_conn =
        netid ? host.net.get_player_manager()->conn_by_netid(netid) : k_HSteamNetConnection_Invalid;

    u32 made = 0, fallback = 0, from_lease = 0, awaiting = 0;
    std::unordered_map<u32, PeerInventoryItem> next;
    next.reserve(pd.inventory.size());

    for (auto& kv : pd.inventory)
    {
        if (pd.bolts_await_report && xrr_section_is_bolt(kv.second.section.c_str()))
        {
            ++awaiting;
            next.emplace(kv.first, std::move(kv.second));
            continue;
        }

        const u16 want = (kv.first <= 0xFFFFu) ? static_cast<u16>(kv.first) : u16(-1);
        XrrItemSnapshot snap = snapshot_of(kv.second);

        if (want != u16(-1) && pd.reserved.erase(want))
        {
            // Freed so the requested-id spawn below can re-reserve it.
            Level().Server->FreeID(want, 0);
        }
        else if (want != u16(-1) && netid && xrr::idspace::host_lease_owner_of(want) == netid)
        {
            // A pool-drawn item no channel promoted: the peer's bolts are never saved.
            consume_leased_id_for_spawn(netid, want);
            ++from_lease;
        }
        else if (want != u16(-1) && !Level().Server->xrr_id_is_free(want))
        {
            // No fresh mint: the peer is never told a new key, so the pair would
            // stay desynced.
            char who[192];
            xrr_describe_id_occupant(want, who, sizeof(who));
            Msg("![xrRazom][possess] materialize: id %u (%s) is owned by the loaded world "
                "(occupant %s) — NOT materialised; the peer keeps it, the avatar does not",
                want, snap.section.c_str(), who);
            ++fallback;
            ++s_materialize_lost;
            next.emplace(kv.first, std::move(kv.second));
            continue;
        }

        CSE_Abstract* se = xrr_spawn_item_with_snapshot(alife, snap, pos, lvid, gvid,
                                                        avatar_id, want);
        if (!se)
        {
            Msg("![xrRazom][possess] materialize: spawn(%s) into avatar %u FAILED",
                snap.section.c_str(), avatar_id);
            continue;
        }

        // The avatar itself is never saved, so a saved child would dangle.
        if (CSE_ALifeObject* ao = smart_cast<CSE_ALifeObject*>(se))
            ao->m_flags.set(CSE_ALifeObject::flCanSave, FALSE);

        xrr_defer_item_props(se->ID, snap);
        if (owner_conn != k_HSteamNetConnection_Invalid)
            xrr_suppress_world_item(se->ID, static_cast<u32>(owner_conn));

        kv.second.peer_item_id = se->ID;
        next.emplace(static_cast<u32>(se->ID), std::move(kv.second));
        ++made;
    }

    pd.inventory.swap(next);
    free_orphan_gear_marks(pd);
    if (made)
        s_gear_inflight[avatar_id] = Device.dwTimeGlobal + GEAR_INFLIGHT_MS;
    Msg("[xrRazom][possess] avatar %u ('%s') given a real inventory: %u item(s) (%u from its "
        "lease), %u not materialised (id owned by the loaded world, kept in PeerDb), "
        "%u bolt(s) awaiting the peer's report",
        avatar_id, pd.nickname.c_str(), made, from_lease, fallback, awaiting);
    return made;
}

bool xrr_avatar_gear_pending(u16 avatar_id)
{
    for (const auto& entry : s_pending_materialize)
        if (entry.avatar_id == avatar_id) return true;
    auto it = s_gear_inflight.find(avatar_id);
    if (it == s_gear_inflight.end()) return false;
    if (Device.dwTimeGlobal >= it->second)
    {
        s_gear_inflight.erase(it);
        return false;
    }
    return true;
}

void xrr_drop_all_gear_reservations()
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !g_pGameLevel || !Level().Server) return;
    u32 freed = 0;
    for (auto& kv : mgr->peer_db())
        freed += free_orphan_gear_marks(kv.second);
    if (freed)
        Msg("[xrRazom][possess] session end: released %u gear reservation(s) no PeerDb entry names",
            freed);
}

void xrr_forget_gear_reservations()
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr) return;
    u32 count = 0;
    for (auto& kv : mgr->peer_db())
    {
        count += static_cast<u32>(kv.second.reserved.size());
        kv.second.reserved.clear();   // forget ONLY the generator marks
    }
    if (count)
        Msg("[xrRazom][possess] forgetting %u gear reservation(s) after alife load — the rebuilt "
            "generator never allocated them (id records kept for continuity)", count);
}

u32 xrr_gear_reserve_floor()
{
    // Only max_players peers hold a lease at once, however many characters the
    // sidecar knows; the extra one is world growth.
    return (static_cast<u32>(g_xrr_max_players) + 1) * xrr::idspace::LEASE_INITIAL;
}

void xrr_reserve_gear_ids_after_load()
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !g_pGameLevel || !Level().Server) return;

    xr_vector<PeerPlayerData*> peers;
    for (auto& kv : mgr->peer_db())
        if (kv.second.has_character) peers.push_back(&kv.second);
    std::sort(peers.begin(), peers.end(), [](const PeerPlayerData* first, const PeerPlayerData* second)
    {
        // last_seen is stamped at disconnect and at host save, never at join —
        // a still-connected peer can carry 0 and must not sort behind it.
        if (first->connected != second->connected) return first->connected;
        return first->last_seen > second->last_seen;
    });

    const u32 floor_ids = xrr_gear_reserve_floor();
    bool at_floor = false;
    for (PeerPlayerData* pd : peers)
    {
        const u32 free_ids = 0x10000u - Level().Server->xrr_id_used_count();
        at_floor = at_floor || free_ids < floor_ids;
        if (at_floor)
        {
            Msg("![xrRazom][possess] gear ids re-taken after load: peer %s — skipped at floor "
                "(%u free ids, floor %u); its %u recorded id(s) wait for its rejoin",
                pd->nickname.c_str(), free_ids, floor_ids, (u32)pd->inventory.size());
            continue;
        }
        const GearRetake retake = retake_recorded_gear_ids(*pd, "AT ALIFE LOAD");
        s_gear_probed_at_load += retake.reserved;
        s_gear_taken_at_load  += retake.taken;
        Msg("[xrRazom][possess] gear ids re-taken after load: peer %s — %u reserved, "
            "%u already owned by the loaded save", pd->nickname.c_str(), retake.reserved, retake.taken);
    }
}

// Relies on the avatar's GE_DESTROY dispatching inline: its items' ids are free
// by the time xrr_proxy_release returns.
void xrr_reserve_gear_ids_at_disconnect(u64 netid)
{
    XrrHost* host = xrr_host();
    if (!host || !g_pGameLevel || !Level().Server) return;

    PeerPlayerData* pd = peer_data_of(*host, netid);
    if (!pd || pd->inventory.empty()) return;

    const GearRetake retake = retake_recorded_gear_ids(*pd, "at disconnect");
    Msg("[xrRazom][possess] gear ids re-taken at disconnect: peer %s — %u reserved, "
        "%u already taken (%u still marked from its bundle)", pd->nickname.c_str(),
        retake.reserved, retake.taken, retake.held);
}

static void note_untracked(pcstr seam, pcstr section, u16 id)
{
    if (s_untracked_lines >= XRR_UNTRACKED_MAX_LINES) return;
    ++s_untracked_lines;
    Msg("[xrRazom][possess] %s: %s(%u) is transient or has no cform — not tracked",
        seam, section, id);
}

// ITEM_SPAWN to the other peers comes from the spawn itself, not from here.
bool xrr_promote_peer_item_into_avatar(u64 netid, u16 avatar_id, u16 item_id,
                                       const XrrItemSnapshot& snap)
{
    XrrHost* host = xrr_host();
    if (!host || !g_pGameLevel || !Level().Server) return false;
    if (avatar_id == u16(-1) || item_id == u16(-1) || snap.section.empty()) return false;
    if (!ai().get_alife()) return false;

    if (xrr_section_is_untracked(snap.section.c_str()))
    {
        note_untracked("avatar-promote", snap.section.c_str(), item_id);
        return false;
    }

    // Another channel already made the entity; this ADD is only its record.
    if (xrr_server_entity(item_id))
    {
        ++s_promote_elsewhere;
        return false;
    }

    // The restore-sweep ADDs land on the join bundle's bare reservations before
    // CLIENT_READY. Keyed on the reservation: promotions arm gear_pending too.
    if (const PeerPlayerData* pd = peer_data_of(*host, netid); pd && pd->reserved.count(item_id))
    {
        ++s_promote_bundle;
        return false;
    }

    // Identity or nothing: an entity at any other id is unreachable for the peer,
    // so staying PeerDb-only beats a fresh mint.
    if (!xrr::idspace::host_lease_owner_of(item_id)
        && !Level().Server->xrr_id_is_free(item_id))
    {
        ++s_promote_id_taken;
        Msg("![xrRazom][possess] avatar-promote: id %u (%s) is neither leased nor free — "
            "not promoted; the peer keeps it, the avatar does not",
            item_id, snap.section.c_str());
        return false;
    }

    CObject*     avatar = Level().Objects.net_Find(avatar_id);
    CGameObject* av_go  = avatar ? smart_cast<CGameObject*>(avatar) : nullptr;
    if (!av_go || av_go->getDestroy())
    {
        ++s_promote_failed;
        return false;
    }

    CSE_Abstract* se = host_promote_leased_id(*host, item_id, snap, av_go->Position(),
                                              av_go->ai_location().level_vertex_id(),
                                              av_go->ai_location().game_vertex_id(),
                                              avatar_id);
    if (!se)
    {
        ++s_promote_failed;
        return false;
    }

    // The avatar itself is never saved, so a saved child would dangle.
    if (CSE_ALifeObject* ao = smart_cast<CSE_ALifeObject*>(se))
        ao->m_flags.set(CSE_ALifeObject::flCanSave, FALSE);

    xrr_defer_item_props(se->ID, snap);

    // Until the queued client object exists, the weapon-arm drain must not see
    // an empty hand.
    s_gear_inflight[avatar_id] = Device.dwTimeGlobal + GEAR_INFLIGHT_MS;

    ++s_promote_made;
    Msg("[xrRazom][possess] avatar-promote: %s(%u) created by the peer in its own inventory "
        "-> real entity inside avatar %u", snap.section.c_str(), item_id, avatar_id);
    return true;
}

u32 xrr_promote_reported_lease_bolts(u64 netid, u16 avatar_id, const PeerPlayerData& pd,
                                     u32 sender_conn)
{
    u32 made = 0;
    for (const auto& kv : pd.inventory)
    {
        if (kv.first > 0xFFFFu || !xrr_section_is_bolt(kv.second.section.c_str())) continue;
        const u16 id = static_cast<u16>(kv.first);
        // Only the sender's own lease id is known to name no other host entity.
        if (xrr::idspace::host_lease_owner_of(id) != netid) continue;
        if (xrr_promote_peer_item_into_avatar(netid, avatar_id, id, snapshot_of(kv.second)))
        {
            xrr_suppress_world_item(id, sender_conn);
            ++made;
        }
    }
    return made;
}

bool xrr_avatar_holds_item(u16 avatar_id, u16 item_id, pcstr section)
{
    CInventoryItem* itm = avatar_held_item(avatar_id, item_id);
    if (!itm) return false;
    if (section && *section && xr_strcmp(itm->object().cNameSect().c_str(), section) != 0)
    {
        Msg("![xrRazom][possess] avatar %u holds %s at id %u, not the %s the peer named — "
            "id diverged, treating as not held", avatar_id,
            itm->object().cNameSect().c_str(), item_id, section);
        return false;
    }
    return true;
}

bool xrr_destroy_avatar_item(u16 avatar_id, u16 item_id, u8 reason, pcstr section)
{
    if (!xrr_avatar_holds_item(avatar_id, item_id, section)) return false;
    CInventoryItem* itm = avatar_held_item(avatar_id, item_id);

    // The release detaches through the CLIENT parent (CActor::OnEvent reads
    // H_Parent()), which a pickup in the same drain has not set yet.
    if (!avatar_client_holds(avatar_id, itm))
    {
        defer_avatar_drop(avatar_id, item_id, reason);
        return true;   // held on the server: not the caller's no-op
    }

    release_avatar_item(avatar_id, itm, item_id, reason);
    return true;
}

struct SectionTraits
{
    bool has_cform = true;
    bool transient = false;
    bool anim_item = false;
};

static SectionTraits section_traits_uncached(pcstr section)
{
    SectionTraits traits;
    // line_exist reads false for a missing section, which would refuse it.
    if (!pSettings->section_exist(section)) return traits;
    traits.has_cform = !!pSettings->line_exist(section, "cform");
    // r_bool, not line_exist: device_pda_1/2/3 carry an explicit false.
    traits.transient = pSettings->line_exist(section, "release_on_first_update")
        && pSettings->r_bool(section, "release_on_first_update");
    traits.anim_item = pSettings->line_exist(section, "anim_item")
        && pSettings->r_bool(section, "anim_item");
    return traits;
}

static SectionTraits section_traits(pcstr section)
{
    if (!section || !section[0]) return SectionTraits();
    // Keyed to the pSettings instance: reload_system_ini() rebuilds it mid-level
    // (GAMMA does, on a language change).
    static std::unordered_map<xr_string, SectionTraits> s_traits;
    static const CInifile* s_parsed_from = nullptr;
    if (s_parsed_from != pSettings)
    {
        s_traits.clear();
        s_parsed_from = pSettings;
    }
    auto it = s_traits.find(section);
    if (it == s_traits.end())
        it = s_traits.emplace(section, section_traits_uncached(section)).first;
    return it->second;
}

bool xrr_section_has_cform(pcstr section)
{
    return section_traits(section).has_cform;
}

bool xrr_section_is_transient(pcstr section)
{
    return section_traits(section).transient;
}

bool xrr_section_is_untracked(pcstr section)
{
    const SectionTraits traits = section_traits(section);
    return traits.transient || !traits.has_cform;
}

bool xrr_section_is_anim_item(pcstr section)
{
    return section_traits(section).anim_item;
}

bool xrr_section_is_bolt(pcstr section)
{
    if (!section || !section[0]) return false;
    return xr_strcmp(section, "bolt") == 0 || xr_strcmp(section, "bolt_bullet") == 0;
}

bool xrr_section_is_multiuse(pcstr section)
{
    if (!section || !section[0] || !pSettings->section_exist(section)) return false;
    if (!pSettings->line_exist(section, "class")
        || xr_strcmp(pSettings->r_string(section, "class"), "II_FOOD") != 0) return false;
    if (!pSettings->line_exist(section, "use_condition")
        || !pSettings->r_bool(section, "use_condition")) return false;
    return pSettings->line_exist(section, "max_uses")
        && pSettings->r_float(section, "max_uses") > 1.f;
}

void xrr_forget_avatar_item_by_avatar(u16 avatar_id, u16 item_id)
{
    XrrHost* host = xrr_host();
    if (!host) return;

    const u64 netid = host->net.dummies().peer_netid(avatar_id);
    if (netid == 0) return;

    XrrPlayerManager* pm = host->net.get_player_manager();
    if (!pm) return;
    const xr_string nick = pm->peer_nickname(netid);
    if (!nick.empty())
        host->net.peer_db().on_item_remove(nick.c_str(), static_cast<u32>(item_id));
}

// The live object wins over the record, which is only as fresh as the last MUTATE.
static u16 consume_units_of(CInventoryItem* itm, const PeerInventoryItem& rec, bool multiuse)
{
    if (!multiuse) return 1;
    if (CEatableItem* eat = itm->cast_eatable_item())
    {
        const int uses = eat->GetRemainingUses();
        if (uses > 0) return static_cast<u16>(uses);
    }
    return rec.remaining_uses > 0 ? rec.remaining_uses : 1;
}

namespace
{
struct PartyCand
{
    u16       id;
    u16       units;
    bool      belt;
    xr_string nick;   // copied, not referenced: the take loop mutates PeerDb
};
}

// Collected before taking anything: a release or a transfer re-enters PeerDb, so
// nothing may mutate it mid-iteration. Belt last (GAMMA's frar never takes a worn
// artefact), then smallest first, party-wide: the overshoot stays minimal and
// nearly-spent items go before fresh ones.
static void collect_party_candidates(XrrHost& host, pcstr section, bool multiuse,
                                     xr_vector<PartyCand>& cands, u32& unreachable)
{
    for (auto& kv : host.net.peer_db())
    {
        PeerPlayerData& pd = kv.second;
        if (!pd.connected) continue;

        const u16 avatar_id = host.net.dummies().avatar_id(pd.netid);
        if (avatar_id == u16(-1)) continue;

        for (const auto& item_kv : pd.inventory)
        {
            const PeerInventoryItem& rec = item_kv.second;
            if (xr_strcmp(rec.section.c_str(), section) != 0) continue;
            const u16 id = static_cast<u16>(item_kv.first);
            CInventoryItem* itm = avatar_held_item(avatar_id, id);
            if (!itm)
            {
                // Left PeerDb-only by the materialise: no host entity to act on.
                ++unreachable;
                continue;
            }
            cands.push_back({ id, consume_units_of(itm, rec, multiuse),
                              itm->CurrPlace() == eItemPlaceBelt, kv.first });
        }
    }

    std::sort(cands.begin(), cands.end(), [](const PartyCand& first, const PartyCand& second)
              { return first.belt != second.belt ? second.belt : first.units < second.units; });
}

u16 xrr_gather_party_section(pcstr section, u16 want)
{
    XrrHost* host = xrr_host();
    if (!host || !g_pGameLevel || !section || !section[0] || want == 0)
        return 0;

    CObject* actor = Level().CurrentEntity();
    if (!actor) return 0;
    const u16 actor_id = static_cast<u16>(actor->ID());

    const bool multiuse = xrr_section_is_multiuse(section);
    u32 unreachable = 0;
    xr_vector<PartyCand> cands;
    collect_party_candidates(*host, section, multiuse, cands, unreachable);

    // An unsplittable last instance moves whole; its spare uses stay with the host.
    u16 moved = 0;
    for (const PartyCand& candidate : cands)
    {
        if (moved >= want) break;
        if (host_transfer_item(*host, candidate.id, actor_id, nullptr, 0))
            moved = static_cast<u16>(moved + candidate.units);
    }

    Msg("[xrRazom][possess] party gather %s: asked=%u moved=%u unit=%s candidates=%u "
        "unreachable=%u", section, want, moved, multiuse ? "uses" : "items",
        u32(cands.size()), unreachable);
    return moved;
}

u16 xrr_consume_party_section(pcstr section, u16 want)
{
    XrrHost* host = xrr_host();
    if (!host || !g_pGameLevel || !section || !section[0] || want == 0)
        return 0;

    const bool multiuse = xrr_section_is_multiuse(section);
    u16 taken           = 0;
    u32 unreachable     = 0;
    u32 overshoot       = 0;

    xr_vector<PartyCand> cands;
    collect_party_candidates(*host, section, multiuse, cands, unreachable);
    const u32 candidates_seen = u32(cands.size());

    for (const PartyCand& candidate : cands)
    {
        if (taken >= want) break;

        // Never split (that needs a host fact aimed at the peer's own hands): the
        // last instance overshoots, since skipping it would falsely complete the task.
        if (taken + candidate.units > want)
            overshoot += (taken + candidate.units) - want;

        // Re-armed so a dialog effect or on_cancel is covered, not just on_complete.
        xrr_arm_quest_consume_window();
        xrr_release_entity(candidate.id);

        // Not left to the peer's echo: a second consume this frame must not count
        // a destroyed entity.
        host->net.peer_db().on_item_remove(candidate.nick.c_str(), candidate.id);

        taken = static_cast<u16>(taken + candidate.units);
    }

    const pcstr unit = multiuse ? "uses" : "items";
    Msg("[xrRazom][possess] party consume %s: asked=%u took=%u unit=%s candidates=%u "
        "unreachable=%u overshoot=%u", section, want, taken, unit, candidates_seen,
        unreachable, overshoot);

    if (candidates_seen == 0 && unreachable == 0)
    {
        Msg("[xrRazom][possess] party consume %s: no peer holds one (already "
            "removed, or none carried)", section);
    }
    else if (taken < want)
    {
        Msg("![xrRazom][possess] party consume %s: SHORT by %u %s — %s", section,
            want - taken, unit,
            unreachable ? "some copies have no host entity (the materialise skipped them)"
                        : "the party did not hold enough");
    }
    else if (overshoot)
    {
        // Known gap: vanilla would hand back the difference.
        Msg("[xrRazom][possess] party consume %s: took %u extra %s — the last "
            "instance could not be split, no change given", section, overshoot, unit);
    }
    return taken;
}

void xrr_mutate_avatar_item(u16 avatar_id, u16 item_id, u16 field_mask,
                            const PeerInventoryItem& diff)
{
    if (0 == (field_mask & ~u16(INV_F_SLOT | INV_F_PLACE))) return;

    // The server parent, not the client object: a copy not yet online still takes the
    // write the host forwards to everyone else.
    CSE_Abstract* se = xrr_server_entity(item_id);
    if (avatar_id == u16(-1) || !se || se->ID_Parent != avatar_id) return;
    CInventoryItem* itm = avatar_held_item(avatar_id, item_id);

    // No local blob: the diff carries a changed one, and capturing it would cost a
    // Lua call per condition tick only to re-apply itself.
    XrrItemSnapshot snap = itm ? XrrItemSnapshot::from_item(itm, /*with_se_data=*/false)
                               : xrr_item_snapshot_of_se(se, /*with_se_data=*/false);
    xrr_merge_inv_fields(field_mask, diff, snap);
    if (!itm) snap.stated_mask = field_mask;

    // SLOT / PLACE stay unapplied: the equip channel owns the avatar's loadout.
    xrr_apply_item_refresh(se, itm, snap);
    if (!itm) xrr_item_write_binder_tables(se, field_mask, snap);
}

// InvFieldMask codec: one field order, so an edit changes both ITEM_INTENT MUTATE
// and ITEM_STATE.

void xrr_merge_inv_fields(u16 field_mask, const PeerInventoryItem& diff,
                          XrrItemSnapshot& snap)
{
    if (field_mask & INV_F_CONDITION)      snap.condition      = diff.condition;
    if (field_mask & INV_F_COUNT)          snap.ammo_count     = diff.count;
    if (field_mask & INV_F_AMMO_ELAPSED)   snap.ammo_elapsed   = diff.ammo_elapsed;
    if (field_mask & INV_F_AMMO_TYPE)      snap.ammo_type      = diff.ammo_type;
    if (field_mask & INV_F_GL_GRENADES)    snap.gl_grenades    = diff.gl_grenades;
    if (field_mask & INV_F_ADDON_STATE)
    {
        snap.addon_state   = diff.addon_state;
        snap.scope_index   = diff.scope_index;
        snap.scope_section = diff.scope_section;
    }
    if (field_mask & INV_F_REMAINING_USES) snap.remaining_uses = diff.remaining_uses;
    if (field_mask & INV_F_UPGRADES)
    {
        snap.upgrades.clear();
        snap.upgrades.reserve(diff.upgrades.size());
        for (const auto& upg : diff.upgrades)
            snap.upgrades.emplace_back(upg);
    }
    if (field_mask & INV_F_ATTACHED)       snap.attached       = diff.attached;
    if (field_mask & INV_F_INSTANCE)       snap.instance_record = diff.instance_record;
    // An empty field is no statement: a clear travels as a blob carrying the m_data pair.
    if ((field_mask & INV_F_SE_DATA) && !diff.se_data_blob.empty())
        snap.se_data_blob = diff.se_data_blob;
}

bool xrr_read_inv_fields(XrrReader& rd, u16 field_mask, PeerInventoryItem& out)
{
    if (field_mask & INV_F_CONDITION)      out.condition      = rd.r_f32();
    if (field_mask & INV_F_COUNT)          out.count          = rd.r_u16();
    if (field_mask & INV_F_AMMO_ELAPSED)   out.ammo_elapsed   = rd.r_u16();
    if (field_mask & INV_F_ADDON_STATE)
    {
        out.addon_state = rd.r_u8();
        xrr_read_scope(rd, out.scope_index, out.scope_section);
    }
    if (field_mask & INV_F_SLOT)           out.slot           = rd.r_u8();
    if (field_mask & INV_F_PLACE)          out.place          = rd.r_u8();
    if (field_mask & INV_F_REMAINING_USES) out.remaining_uses = rd.r_u8();
    if (field_mask & INV_F_UPGRADES)
    {
        const u8 count = rd.r_u8();
        out.upgrades.reserve(count);
        for (u8 i = 0; i < count && rd.good(); ++i)
        {
            XrrStrView sv = rd.r_str();
            out.upgrades.emplace_back(sv.ptr, sv.len);
        }
    }
    if (field_mask & INV_F_AMMO_TYPE)      out.ammo_type      = rd.r_u8();
    // Out of bit order (0x400 vs SE_DATA's 0x200): the variable-length blob stays last.
    if (field_mask & INV_F_GL_GRENADES)    out.gl_grenades    = rd.r_u8();
    if (field_mask & INV_F_FIXED)
    {
        out.fixed = rd.r_u8() != 0;
        if (out.fixed)
        {
            out.fixed_pos   = rd.r_vec3();
            out.fixed_angle = rd.r_vec3();
        }
    }
    if (field_mask & INV_F_ATTACHED)       out.attached       = rd.r_u8() != 0;
    if (field_mask & INV_F_INSTANCE)
    {
        if (!xrr_read_se_blob_field(rd, out.instance_record)) return false;
    }
    if (field_mask & INV_F_SE_DATA)
    {
        if (!xrr_read_se_blob_field(rd, out.se_data_blob)) return false;
    }
    return rd.good();
}

void xrr_write_inv_fields(XrrWriter& writer, u16 field_mask, const XrrItemSnapshot& src)
{
    if (field_mask & INV_F_CONDITION)      writer.w_f32(src.condition);
    if (field_mask & INV_F_COUNT)          writer.w_u16(static_cast<u16>(src.ammo_count));
    if (field_mask & INV_F_AMMO_ELAPSED)   writer.w_u16(static_cast<u16>(src.ammo_elapsed));
    if (field_mask & INV_F_ADDON_STATE)
    {
        writer.w_u8(src.addon_state);
        xrr_write_scope(writer, src.scope_index, src.scope_section);
    }
    // No SLOT / PLACE: only ITEM_INTENT carries them, written by its own sender.
    if (field_mask & INV_F_REMAINING_USES) writer.w_u8(src.remaining_uses);
    if (field_mask & INV_F_UPGRADES)
    {
        const u8 count = src.upgrades.size() < 255 ? static_cast<u8>(src.upgrades.size()) : u8(255);
        writer.w_u8(count);
        for (u8 i = 0; i < count; ++i)
            writer.w_str(src.upgrades[i].c_str());
    }
    if (field_mask & INV_F_AMMO_TYPE)      writer.w_u8(src.ammo_type);
    if (field_mask & INV_F_GL_GRENADES)    writer.w_u8(src.gl_grenades);
    if (field_mask & INV_F_FIXED)
    {
        // The live object's pose, so the peer pins its copy where the host's rests
        // rather than where the spawn's anti-sink lift left it.
        CObject* obj = g_pGameLevel ? Level().Objects.net_Find(src.item_id) : nullptr;
        const bool fixed = obj && xrr_item_is_fixed(src.item_id);
        writer.w_u8(fixed ? 1u : 0u);
        if (fixed)
        {
            Fvector ang;
            obj->XFORM().getXYZ(ang);   // the inverse of the setXYZ the peer poses with
            writer.w_vec3(obj->XFORM().c);
            writer.w_vec3(ang);
        }
    }
    if (field_mask & INV_F_ATTACHED)       writer.w_u8(src.attached ? 1u : 0u);
    if (field_mask & INV_F_INSTANCE)       xrr_write_se_blob_field(writer, src.instance_record);
    if (field_mask & INV_F_SE_DATA)        xrr_write_se_blob_field(writer, src.se_data_blob);
}

u16 xrr_inv_fields_diff(const XrrItemSnapshot& before, const XrrItemSnapshot& after)
{
    u16 mask = 0;
    if (before.condition      != after.condition)      mask |= INV_F_CONDITION;
    if (before.ammo_count     != after.ammo_count)     mask |= INV_F_COUNT;
    if (before.ammo_elapsed   != after.ammo_elapsed)   mask |= INV_F_AMMO_ELAPSED;
    if (before.addon_state    != after.addon_state
        || before.scope_index != after.scope_index)    mask |= INV_F_ADDON_STATE;
    if (before.remaining_uses != after.remaining_uses) mask |= INV_F_REMAINING_USES;
    if (before.upgrades       != after.upgrades)       mask |= INV_F_UPGRADES;
    if (before.ammo_type      != after.ammo_type)      mask |= INV_F_AMMO_TYPE;
    if (before.gl_grenades    != after.gl_grenades)    mask |= INV_F_GL_GRENADES;
    if (before.instance_record != after.instance_record) mask |= INV_F_INSTANCE;
    if (!before.se_data_blob.empty() && !after.se_data_blob.empty()
        && before.se_data_blob != after.se_data_blob)
        mask |= INV_F_SE_DATA;
    // No ATTACHED: a peer's own torch toggle would become a MUTATE fighting
    // PLAYER_EQUIPPED on its avatar.
    return mask;
}

bool xrr_apply_item_state(u16 item_id, u16 field_mask, const PeerInventoryItem& diff)
{
    field_mask &= ~u16(INV_F_SLOT | INV_F_PLACE);
    if (!field_mask || !g_pGameLevel) return false;

    CSE_Abstract* se = xrr_server_entity(item_id);
    if (!se || !smart_cast<CSE_ALifeItem*>(se))
        return false;

    // Our own items are peer-authoritative: a host fact would fight our report.
    if (CObject* me = Level().CurrentEntity())
        if (se->ID_Parent == me->ID())
            return false;

    CObject* obj = Level().Objects.net_Find(item_id);
    CInventoryItem* itm = (obj && !obj->getDestroy()) ? smart_cast<CInventoryItem*>(obj) : nullptr;

    // An item in an offline container has no CObject; its CSE stands in.
    XrrItemSnapshot snap = itm ? XrrItemSnapshot::from_item(itm, /*with_se_data=*/false)
                               : xrr_item_snapshot_of_se(se, /*with_se_data=*/false);
    xrr_merge_inv_fields(field_mask, diff, snap);
    snap.stated_mask = field_mask;
    xrr_apply_item_refresh(se, itm, snap);
    if (!itm) xrr_item_write_binder_tables(se, field_mask, snap);
    // A queued props entry drains later and would undo this state; the CSE holds no
    // client-only field (attached among them).
    xrr_merge_pending_item_props(item_id, field_mask, diff);
    return true;
}

namespace
{
    struct PendingSettle { u16 item_id; u64 netid; u32 frame; };
    xr_vector<PendingSettle> s_pending_settles;
}

void xrr_queue_avatar_materialize(u64 netid, u16 avatar_id)
{
    for (auto& entry : s_pending_materialize)
        if (entry.netid == netid) { entry.avatar_id = avatar_id; return; }
    s_pending_materialize.push_back({ netid, avatar_id });
}

void xrr_note_avatar_item_reject(u16 item_id, u16 parent_id)
{
    XrrHost* host = xrr_host();
    if (!host) return;
    if (!xrr_is_player_dummy(parent_id)) return;

    // A live peer reports its own gear moves over ITEM_INTENT.
    CObject* av = g_pGameLevel ? Level().Objects.net_Find(parent_id) : nullptr;
    CEntityAlive* alive = av ? smart_cast<CEntityAlive*>(av) : nullptr;
    if (!alive || alive->g_Alive()) return;

    const u64 netid = host->net.dummies().peer_netid(parent_id);
    if (!netid) return;

    s_pending_settles.push_back({ item_id, netid, Device.dwFrame });
}

void xrr_tick_possession(XrrHost& host)
{
    drain_avatar_drops();

    if (!s_pending_materialize.empty() && g_pGameLevel)
    {
        auto done = std::remove_if(s_pending_materialize.begin(), s_pending_materialize.end(),
            [&host](const PendingMaterialize& pending)
            {
                // No deadline: a released avatar ends the wait here, and the next
                // CLIENT_READY re-queues with the new one.
                if (host.net.dummies().avatar_id(pending.netid) != pending.avatar_id)
                {
                    Msg("[xrRazom][possess] materialize: avatar %u of peer %llu released "
                        "before it came online — gear waits for the next CLIENT_READY",
                        pending.avatar_id, pending.netid);
                    return true;
                }
                CObject* av = Level().Objects.net_Find(pending.avatar_id);
                if (!av || av->getDestroy()) return false;
                xr_string nick = host.net.get_player_manager()->peer_nickname(pending.netid);
                PeerPlayerData* pd = nick.empty() ? nullptr : host.net.peer_db().find(nick.c_str());
                if (!pd)
                {
                    Msg("![xrRazom][possess] materialize: no PeerDb entry for peer %llu — skipped", pending.netid);
                    return true;
                }
                host_materialize_avatar_inventory(host, pending.netid, pending.avatar_id, *pd);
                return true;
            });
        s_pending_materialize.erase(done, s_pending_materialize.end());
    }

    if (s_pending_settles.empty()) return;

    xrServer* server = g_pGameLevel ? Level().Server : nullptr;

    auto dead = std::remove_if(s_pending_settles.begin(), s_pending_settles.end(),
        [&](const PendingSettle& settle)
        {
            if (settle.frame >= Device.dwFrame) return false;   // decide next frame
            if (!server) return true;

            // A destroy (rejoin release, level teardown) drops the server entity while
            // ALife may keep the CSE; only a looted item is still served. Not looted: kept.
            if (!server->ID_to_entity(settle.item_id))
                return true;

            xr_string nick = host.net.get_player_manager()->peer_nickname(settle.netid);
            if (nick.empty()) return true;
            PeerPlayerData* pd = host.net.peer_db().find(nick.c_str());
            if (!pd) return true;

            auto it = pd->inventory.find(static_cast<u32>(settle.item_id));
            if (it == pd->inventory.end()) return true;
            Msg("[xrRazom][possess] settlement: %s(%u) looted off '%s' corpse — PeerDb entry erased",
                it->second.section.c_str(), settle.item_id, nick.c_str());
            pd->inventory.erase(it);
            return true;
        });
    s_pending_settles.erase(dead, s_pending_settles.end());
}

void xrr_possession_end_objects()
{
    s_pending_avatar_drops.clear();
    s_pending_settles.clear();
    s_pending_materialize.clear();
    s_gear_inflight.clear();
}

void xrr_possession_end_session()
{
    s_pending_avatar_drops.clear();
    s_pending_materialize.clear();
    s_pending_settles.clear();
    s_gear_inflight.clear();
}

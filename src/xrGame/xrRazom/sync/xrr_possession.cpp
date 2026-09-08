#include "stdafx.h"
#include "pch_script.h"
#include "xrr_possession.h"
#include "xrr_item_snapshot.h"
#include "xrr_item_se_data.h"            // InvFieldMask codec: SE blob field
#include "xrr_container_sync.h"          // xrr_spawn_item_with_snapshot, xrr_defer_item_props
#include "../core/xrr_buf.h"             // InvFieldMask codec: XrrReader / XrrWriter
#include "xrr_entity_release.h"          // xrr_release_entity (online-safe GE_DESTROY)
#include "xrr_world_items.h"             // xrr_suppress_world_item, verb exemption + fixup hooks
#include "../core/xrr_engine_bridge.h"   // xrr_is_player_dummy, spike declarations
#include "../core/xrr_id_space.h"        // lease owner/consume, possession mint
#include "../mirror/xrr_mirror_registry.h"  // forget_weapon_item / is_torch_item
#include "../net/xrr_net_manager.h"
#include "../net/xrr_net_rpc.h"          // InvFieldMask, XrrInvRemoveReason
#include "../net/xrr_host_transition.h"  // save-load re-mint queue: skip stale reservations
#include "../player/xrr_peer_data.h"
#include "../player/xrr_peer_db.h"
#include "../player/xrr_player_manager.h"
#include "ai_object_location.h"
#include "Level.h"
#include "../../xrEngine/xr_object_list.h"
#include "GameObject.h"
#include "entity_alive.h"                // g_Alive() gate on the settlement seam
#include "Inventory_item.h"
#include "Missile.h"                     // thrown-missile carve-out in the flCanSave expectation
#include "eatable_item.h"                // party consume: uses, not instances
#include <algorithm>                     // party consume: smallest-instance-first
#include "InventoryOwner.h"              // verb: destination CanTakeItem pre-check
#include "Inventory.h"                   // verb: CInventory::CanTakeItem
#include "game_cl_base.h"                // Game().SendPickUpEvent
#include "xrMessages.h"                  // GE_TRADE_SELL/BUY, GE_OWNERSHIP_REJECT, GE_CHANGE_POS
#include "ai_space.h"
#include "script_engine.h"               // xrr_peer_take_item: the seam's lua_State
#include "../core/xrr_lua_call.h"        // xrr_lua_call_safe
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "xrServer.h"
#include "xrServer_Objects_ALife.h"
#include "xrServer_Objects_ALife_Items.h"
#include <cmath>                         // spike: sin/cos/sqrt
#include <cstdlib>                       // spike: atoi

// ── State refresh ─────────────────────────────────────────────────────
// The entity already exists, so BOTH representations need the values: the CSE
// (what a host save serializes, what a later net_Spawn reads) and the live one.

void xrr_apply_item_refresh(CSE_Abstract* se, CInventoryItem* itm,
                            const XrrItemSnapshot& snap)
{
    if (CSE_ALifeInventoryItem* ii = se->cast_inventory_item())
    {
        ii->m_fCondition = snap.condition;
        ii->m_upgrades.clear();
        ii->m_upgrades.reserve(snap.upgrades.size());
        for (const xr_string& u : snap.upgrades)
            ii->m_upgrades.push_back(shared_str(u.c_str()));
    }
    if (CSE_ALifeItemAmmo* ammo = se->cast_item_ammo())
        ammo->a_elapsed = static_cast<u16>(snap.ammo_count);
    else if (CSE_ALifeItemWeapon* wpn = se->cast_item_weapon())
    {
        wpn->a_elapsed = static_cast<u16>(snap.ammo_elapsed);
        wpn->ammo_type = snap.ammo_type;
        wpn->m_addon_flags.assign(snap.addon_state);
    }
    snap.apply_se_data_to_cse(se->ID);
    if (itm)
        snap.apply_to(itm);
}

// ── The transfer helper ───────────────────────────────────────────────

bool xrr_transfer_item(u16 item_id, u16 new_parent, const Fvector* world_pos,
                       const XrrItemSnapshot* refresh,
                       u32 world_lvid, u16 world_gvid,
                       u32 fact_exclude_conn)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host() || !mgr->is_session_active()) return false;
    if (!g_pGameLevel) return false;

    CObject* obj = Level().Objects.net_Find(item_id);
    CInventoryItem* itm = obj ? smart_cast<CInventoryItem*>(obj) : nullptr;
    if (!itm || obj->getDestroy())
    {
        Msg("![xrRazom][possess] transfer: item %u not a live inventory item", item_id);
        return false;
    }

    // xrr_server_entity also resolves the engine's non-alife NPC bolt, which has
    // no alife registry entry.
    CSE_Abstract* se_abs = xrr_server_entity(item_id);
    CSE_ALifeObject* se = se_abs ? smart_cast<CSE_ALifeObject*>(se_abs) : nullptr;
    if (!se)
    {
        Msg("![xrRazom][possess] transfer: item %u has no server entity", item_id);
        return false;
    }

    // Parentage comes from the SERVER entity, never from the client object: the
    // ownership/reject handlers rewrite ID_Parent synchronously while H_Parent()
    // only catches up a frame later, when the broadcast event drains. Two moves
    // in one drain would otherwise read a stale world.
    const u16 cur_parent_id = se_abs->ID_Parent;

    if (cur_parent_id == new_parent)
    {
        Msg("![xrRazom][possess] transfer: item %u already parented to %u — no-op", item_id, new_parent);
        return false;
    }

    // Refresh lands BEFORE the move becomes visible to anyone else.
    if (refresh)
        xrr_apply_item_refresh(se_abs, itm, *refresh);

    // flCanSave discipline: the expected pre-state is the last transfer's
    // post-state, so a mismatch means some path missed a toggle. A thrown
    // missile is exempt — vanilla mints the flying fake non-savable.
    const bool from_avatar = cur_parent_id != u16(-1) && xrr_is_player_dummy(cur_parent_id);
    const bool to_avatar   = new_parent    != u16(-1) && xrr_is_player_dummy(new_parent);
    CMissile*  missile     = smart_cast<CMissile*>(obj);
    const bool thrown       = cur_parent_id == u16(-1) && missile
                              && missile->destroy_time() != 0xffffffff;
    const bool expected_pre = !from_avatar;   // held by avatar → FALSE, else TRUE
    const bool actual_pre   = !!se->m_flags.test(CSE_ALifeObject::flCanSave);
    if (actual_pre != expected_pre && !thrown)
        Msg("![xrRazom][possess] transfer %s(%u): flCanSave pre-state %d, expected %d — missed toggle upstream",
            se->s_name.c_str(), item_id, actual_pre ? 1 : 0, expected_pre ? 1 : 0);

    if (new_parent == u16(-1))
    {
        // → world at world_pos (vanilla drop_item_and_teleport pair).
        if (!world_pos)
        {
            Msg("![xrRazom][possess] transfer %u: world destination needs a position", item_id);
            return false;
        }
        if (cur_parent_id == u16(-1))
        {
            Msg("![xrRazom][possess] transfer %u: already a world item — no-op", item_id);
            return false;
        }
        NET_Packet P;
        CGameObject::u_EventGen(P, GE_OWNERSHIP_REJECT, cur_parent_id);
        P.w_u16(item_id);
        CGameObject::u_EventSend(P);

        NET_Packet PP;
        CGameObject::u_EventGen(PP, GE_CHANGE_POS, item_id);
        PP.w_vec3(*world_pos);
        CGameObject::u_EventSend(PP);

        // Place the SERVER entity too: the engine's detach copied the PARENT's
        // placement onto the item and GE_CHANGE_POS moved only the live physics
        // shell. Nothing reconciles the two in this game type (CInventoryItem::
        // net_Export returns immediately under IsGameTypeSingle).
        if (CSE_ALifeDynamicObject* dyn = smart_cast<CSE_ALifeDynamicObject*>(se_abs))
        {
            dyn->o_Position = *world_pos;
            if (world_lvid != u32(-1)) dyn->m_tNodeID  = world_lvid;
            if (world_gvid != u16(-1)) dyn->m_tGraphID = world_gvid;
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
            // owner/box → owner (vanilla transfer_item pair). The item is
            // momentarily free-standing between the two events, so the taken
            // seam fires: a non-zero fact_exclude_conn silences it for the peer
            // that already predicted the result locally, 0 tells everyone.
            if (fact_exclude_conn)
                xrr_suppress_world_item(item_id, fact_exclude_conn);

            NET_Packet P;
            CGameObject::u_EventGen(P, GE_TRADE_SELL, cur_parent_id);
            P.w_u16(item_id);
            CGameObject::u_EventSend(P);

            CGameObject::u_EventGen(P, GE_TRADE_BUY, new_parent);
            P.w_u16(item_id);
            CGameObject::u_EventSend(P);
        }
        else
        {
            // ground → owner (vanilla pickup event).
            Game().SendPickUpEvent(new_parent, item_id);
        }
    }

    se->m_flags.set(CSE_ALifeObject::flCanSave, to_avatar ? FALSE : TRUE);

    // The host authored this move, so it records BOTH ends now rather than
    // waiting for the peer's ITEM_INTENT — a peer that disconnects inside that
    // window leaves a stale entry the next rejoin would restore. The peer's own
    // reports stay idempotent, so they become confirmations.
    auto peer_nick_of_avatar = [&](u16 avatar_id) -> xr_string
    {
        const u64 netid = mgr->dummies().peer_netid(avatar_id);
        return netid ? mgr->get_player_manager()->peer_nickname(netid) : xr_string();
    };

    if (to_avatar)
    {
        const xr_string nick = peer_nick_of_avatar(new_parent);
        if (!nick.empty())
            mgr->peer_db().on_item_add(nick.c_str(), item_id,
                xrr_peer_item_from_snapshot(item_id, XrrItemSnapshot::from_item(itm),
                                            static_cast<u8>(std::min(itm->CurrSlot(), u16(0xFE))),
                                            static_cast<u8>(itm->CurrPlace())));
    }
    if (from_avatar)
    {
        const xr_string nick = peer_nick_of_avatar(cur_parent_id);
        if (!nick.empty())
            mgr->peer_db().on_item_remove(nick.c_str(), item_id);
    }

    Msg("[xrRazom][possess] transfer %s(%u): parent %u -> %u%s flCanSave=%d",
        se->s_name.c_str(), item_id, cur_parent_id, new_parent,
        refresh ? " (refreshed)" : "", to_avatar ? 0 : 1);
    return true;
}

// ── A peer's take ────────────────────────────────────────────────────────────

bool xrr_peer_take_item(u16 item_id, u16 avatar_id, u32 fact_exclude_conn)
{
    // A reparent fires no engine take callback, so host bookkeeping keyed on
    // the item (world-loot spawn tables, aged-item GC, spawned-artefact tables,
    // RF targets) would keep the id forever. Lua fans this out via xrRazom's own
    // xrr_on_peer_item_take, not a vanilla take contract — this taker is
    // neither NPC nor player. Without a live object the transfer refuses, so
    // the seam stays silent too.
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
    return xrr_transfer_item(item_id, avatar_id, nullptr, baked ? &after : nullptr,
                             u32(-1), u16(-1), fact_exclude_conn);
}

// ── The peer-side move verb ──────────────────────────────────────────────────
//
// Counterpart of xrr_transfer_item above, sharing its event vocabulary because
// the peer runs its own in-process xrServer and processes them the same way.
// What differs is the surrounding policy — the per-machine duties in the header.

// The item the verb is detaching from OUR OWN actor right now, for the length of
// one synchronous event dispatch. u16(-1) = nothing in flight.
static u16 s_verb_moving_own = u16(-1);

bool xrr_verb_is_moving_own_item(u16 local_id)
{
    return s_verb_moving_own != u16(-1) && s_verb_moving_own == local_id;
}

// Set for the whole event-dispatch stretch of xrr_move_item so a verb-applied
// fact reaches the LOCAL engine — the routing seams stand down. See the header.
static bool s_verb_applying = false;

bool xrr_verb_applying()
{
    return s_verb_applying;
}

// ── In-flight intent guard — see the header ─────────────────────────────────
static constexpr u32 XRR_INTENT_INFLIGHT_TTL_MS = 5000;
static xr_map<u16, u32> s_intent_inflight;   // item id → send tick

void xrr_intent_mark_inflight(u16 item_id)
{
    s_intent_inflight[item_id] = Device.dwTimeGlobal;
}

bool xrr_intent_inflight(u16 item_id)
{
    auto it = s_intent_inflight.find(item_id);
    if (it == s_intent_inflight.end()) return false;
    if (Device.dwTimeGlobal - it->second >= XRR_INTENT_INFLIGHT_TTL_MS)
    {
        s_intent_inflight.erase(it);
        return false;
    }
    return true;
}

void xrr_intent_clear_inflight(u16 item_id)
{
    s_intent_inflight.erase(item_id);
}

void xrr_intent_clear_all_inflight()
{
    s_intent_inflight.clear();
}

bool xrr_move_item(u32 host_item_id, u32 dest_host_id, const Fvector* world_pos,
                   u32 world_lvid, u16 world_gvid, bool host_stated)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || mgr->is_host() || !mgr->is_session_active()) return false;
    if (!g_pGameLevel || !Level().Server) return false;
    if (host_item_id > 0xFFFFu)
    {
        Msg("![xrRazom][possess] move: host id %u out of range", host_item_id);
        return false;
    }

    const bool to_world = (dest_host_id == 0xFFFFu);
    // "The destination is YOU" — the host rewrites it per-recipient because we
    // cannot resolve our own avatar's host id. The one sanctioned duty-7 exception.
    const bool to_self  = (dest_host_id == XRR_ITEM_DEST_SELF);
    if (to_world && !world_pos)
    {
        Msg("![xrRazom][possess] move %u: world destination needs a position", host_item_id);
        return false;
    }

    // ── Resolve through xrr_server_entity, not the alife registry ───────────
    // The engine's non-alife NPC bolt is a real parented server entity with NO
    // registry entry (xrr_entity_release.cpp:49-55), and it is ordinary lootable
    // shared loot the verb must be able to move.
    const u16 local_id = static_cast<u16>(host_item_id);

    CSE_Abstract* se_abs = xrr_server_entity(local_id);
    CSE_ALifeObject* se  = se_abs ? smart_cast<CSE_ALifeObject*>(se_abs) : nullptr;
    if (!se)
    {
        Msg("![xrRazom][possess] move: host %u -> local %u has no server entity",
            host_item_id, local_id);
        return false;
    }
    if (!smart_cast<CSE_ALifeItem*>(se_abs))
    {
        // Class guard: a creature / world object / proxy wearing the same number
        // must survive a stray verb call.
        Msg("![xrRazom][possess] move: host %u -> local %u is %s, not an item — refused",
            host_item_id, local_id, se_abs->s_name.c_str());
        return false;
    }

    // Both ends must be ONLINE locally: Process_event_ownership gates the parent
    // write behind is_object_valid_on_svclient for BOTH ids, which needs a live
    // CGameObject. Mirror NPCs go offline by distance, so a distant one is not a
    // legal source or destination; avatars are pinned and a corpse is legal.
    CObject* obj = Level().Objects.net_Find(local_id);
    CInventoryItem* itm = obj ? smart_cast<CInventoryItem*>(obj) : nullptr;
    if (!itm || obj->getDestroy())
    {
        Msg("![xrRazom][possess] move: host %u -> local %u is not a live inventory item",
            host_item_id, local_id);
        return false;
    }

    // Section cross-check: two views of ONE entity can only disagree when
    // `local_id` resolved to two different things. Self-consistency only — the
    // primitive takes no section, so a caller that has one must check it itself.
    if (xr_strcmp(se_abs->s_name.c_str(), itm->object().cNameSect().c_str()) != 0)
    {
        Msg("![xrRazom][possess] move: local %u CSE says %s but the object says %s — id diverged, "
            "refused", local_id, se_abs->s_name.c_str(), itm->object().cNameSect().c_str());
        return false;
    }

    // A mirror's device_torch is peer-local furniture owned outright by the
    // registry, never shared-world loot.
    if (mgr->mirrors().is_torch_item(local_id))
    {
        Msg("![xrRazom][possess] move: local %u is a registry-owned mirror torch — refused",
            local_id);
        return false;
    }

    // Parentage from the SERVER entity, never H_Parent() — see xrr_transfer_item.
    const u16 cur_parent = se_abs->ID_Parent;

    // ── Never touch the local actor's own items ─────────────────────────────
    // Every machine's actor is id 0 locally, so an incoming 0 can only mean "my
    // own actor" — the host's avatar rides the wire as a minted stand-in id.
    CObject* me = Level().CurrentEntity();
    if (!me)
    {
        // Without our own id that guard is unenforceable; refuse rather than
        // run the checks vacuously.
        Msg("![xrRazom][possess] move %u: no local actor — refused (duty 7 is unenforceable)",
            host_item_id);
        return false;
    }
    const u16 my_id = static_cast<u16>(me->ID());
    if (cur_parent == my_id && !to_self && !host_stated)
    {
        Msg("![xrRazom][possess] move: local %u is held by THIS peer's own actor — refused "
            "(the peer owns its own inventory; ITEM_INTENT reports it)", local_id);
        return false;
    }

    // ── Destination resolve ──────────────────────────────────────────────────
    u16 dest_local = u16(-1);
    if (to_self)
    {
        dest_local = my_id;
    }
    else if (!to_world)
    {
        if (dest_host_id > 0xFFFFu)
        {
            Msg("![xrRazom][possess] move %u: destination id %u out of range",
                host_item_id, dest_host_id);
            return false;
        }
        dest_local = static_cast<u16>(dest_host_id);

        if (dest_local == my_id)
        {
            Msg("![xrRazom][possess] move %u: destination %u resolved to THIS peer's own actor "
                "— refused (duty 7)", host_item_id, dest_host_id);
            return false;
        }
    }

    const u16 want_parent = to_world ? u16(-1) : dest_local;
    if (cur_parent == want_parent)
    {
        // The authoritative "already true" test, run after resolution so a host
        // id that aliases a local one cannot fool it. Commonly benign — an NPC
        // death re-parents into the corpse on every machine — hence capped, not
        // silent.
        static u32 s_noop_lines = 0;
        if (s_noop_lines < 20)
        {
            ++s_noop_lines;
            Msg("[xrRazom][possess] move: local %u already parented to %u — no-op",
                local_id, want_parent);
        }
        return false;
    }

    CObject* dst = nullptr;
    if (!to_world)
    {
        dst = Level().Objects.net_Find(dest_local);
        if (!dst || dst->getDestroy())
        {
            Msg("![xrRazom][possess] move %u: destination host %u -> local %u not live locally "
                "(offline mirror?) — refused", host_item_id, dest_host_id, dest_local);
            return false;
        }

        // A take the destination refuses is destructive on a peer: the engine
        // answers with its own GE_OWNERSHIP_REJECT, which lands in
        // s_pending_peer_destroys and kills the item a frame later. Running the
        // predicate up-front is the only way to change NOTHING on failure.
        if (CInventoryOwner* dst_io = smart_cast<CInventoryOwner*>(dst))
        {
            if (!dst_io->inventory().CanTakeItem(itm))
            {
                Msg("![xrRazom][possess] move %u (%s): destination %u would refuse the take "
                    "(CanTakeItem) — refused up-front, nothing changed",
                    host_item_id, se_abs->s_name.c_str(), dest_local);
                return false;
            }
        }
    }

    // ── Exempt this move from s_pending_peer_destroys ───────────────────────
    // A verb-issued detach has exactly the signature xrr_on_world_item_reject's
    // peer branch selects for, so without this the drain undoes the move a frame
    // later. Both arms detach first, so one arming covers both — and it must
    // precede the send: on a peer the reject fires INLINE inside u_EventSend.
    if (cur_parent != u16(-1))
        xrr_exempt_peer_destroy(local_id);

    // ── The same exemption, for the one source the actor guard allows ───────
    // A host-stated move OUT of our own actor fires CActor::OnItemDrop inside
    // the synchronous u_EventSend below; unmarked, the drop bridge reads it as a
    // ground drop and asks the host to drop an item it just gave away.
    const bool own_source = (cur_parent == my_id);
    if (own_source) s_verb_moving_own = local_id;

    // The routing seams stand down while the verb dispatches — its ground→owner
    // arm calls SendPickUpEvent, which is itself a routed seam.
    s_verb_applying = true;

    if (to_world)
    {
        NET_Packet P;
        CGameObject::u_EventGen(P, GE_OWNERSHIP_REJECT, cur_parent);
        P.w_u16(local_id);
        CGameObject::u_EventSend(P);

        NET_Packet PP;
        CGameObject::u_EventGen(PP, GE_CHANGE_POS, local_id);
        PP.w_vec3(*world_pos);
        CGameObject::u_EventSend(PP);

        // Place the SERVER entity too, same reasoning as the host twin.
        if (CSE_ALifeDynamicObject* dyn = smart_cast<CSE_ALifeDynamicObject*>(se_abs))
        {
            dyn->o_Position = *world_pos;
            if (world_lvid != u32(-1)) dyn->m_tNodeID  = world_lvid;
            if (world_gvid != u16(-1)) dyn->m_tGraphID = world_gvid;
        }
    }
    else if (cur_parent != u16(-1))
    {
        // The container-transfer mark CScriptGameObject::TransferItem would have
        // set (the verb sends the GE pair itself): item_money's consumption
        // fires OnItemDrop right after the take, and unmarked the drop bridge
        // reads that as a ground drop. No-op for non-container sources.
        if (to_self)
            xrr_suppress_if_container(cur_parent, my_id, local_id);

        // owner/box → owner. SELL/BUY, not a take: GE_OWNERSHIP_TAKE only works
        // on a free-standing item (Process_event_ownership:59).
        NET_Packet P;
        CGameObject::u_EventGen(P, GE_TRADE_SELL, cur_parent);
        P.w_u16(local_id);
        CGameObject::u_EventSend(P);

        CGameObject::u_EventGen(P, GE_TRADE_BUY, dest_local);
        P.w_u16(local_id);
        CGameObject::u_EventSend(P);
    }
    else
    {
        // ground → owner (vanilla pickup event).
        Game().SendPickUpEvent(dest_local, local_id);
    }

    s_verb_applying = false;
    if (own_source) s_verb_moving_own = u16(-1);

    // Server-side verify: the events ran synchronously in the peer's own
    // xrServer, so ID_Parent already reflects every gate the SERVER applied. (A
    // CLIENT-side CanTakeItem refusal is a frame later — pre-empted above.)
    if (se_abs->ID_Parent != want_parent)
    {
        Msg("![xrRazom][possess] move %s(local %u): asked for parent %u, server left it at %u — "
            "the move did NOT land. The detach half already ran, so the item is free-standing "
            "at its old holder (the destroy exemption kept it alive).",
            se_abs->s_name.c_str(), local_id, want_parent, se_abs->ID_Parent);
        return false;
    }

    // ── Force flCanSave = FALSE — except into our own actor ─────────────────
    // Mandatory: every other destination on a peer is host-authoritative and
    // re-synced on world entry, so a serialized copy resurrects untracked and
    // duplicates the host's re-send. Our own inventory is peer-authoritative and
    // must persist. The host's policy is the INVERSE — deliberately not copied.
    se->m_flags.set(CSE_ALifeObject::flCanSave, to_self ? TRUE : FALSE);

    // ── Re-point or erase m_weapons[client] ─────────────────────────────────
    const u16 forgot = mgr->mirrors().forget_weapon_item(local_id);

    // ── Queue the physics fixup on the world arm ────────────────────────────
    // The item is ALREADY online, so it takes neither of xrr_world_items' spawn
    // fixups and its physics shell would keep the pose it had inside its old
    // parent. Identity rotation: this path places the item, it does not pose it.
    if (to_world)
    {
        xrr_queue_world_item_fixup(local_id, *world_pos, Fvector{0.f, 0.f, 0.f});
    }

    Msg("[xrRazom][possess] move %s(host %u/local %u): parent %u -> %u%s%s%s",
        se_abs->s_name.c_str(), host_item_id, local_id, cur_parent, want_parent,
        to_world ? " (world)" : "",
        to_self  ? " (self)"  : "",
        forgot != u16(-1) ? " [dropped tracked-weapon binding]" : "");
    return true;
}

// ── Spike: xrr_spike_move ────────────────────────────────────────────────────
// Peer-side console exercise of xrr_move_item's detach-to-world arm; argument
// forms in docs/xrr_sync_reference.md, "xrr_spike_move console command".

namespace
{
    constexpr float SPIKE_RADIUS = 15.f;

    // 1 m in front of the actor, at its feet — flattened so an actor looking up
    // or down still drops at foot level.
    Fvector spike_ground_pos(CObject* actor)
    {
        Fvector fwd = actor->XFORM().k;
        fwd.y = 0.f;
        if (fwd.magnitude() < EPS_S) fwd.set(0.f, 0.f, 1.f);
        fwd.normalize();
        Fvector pos = actor->Position();
        pos.mad(fwd, 1.f);
        return pos;
    }

    // The active item if there is one, else the first non-torch inventory entry.
    u16 spike_pick_item(XrrNetManager* mgr, CObject* mirror)
    {
        CInventoryOwner* io = smart_cast<CInventoryOwner*>(mirror);
        if (!io) return u16(-1);

        if (CInventoryItem* active = io->inventory().ActiveItem())
        {
            const u16 id = static_cast<u16>(active->object().ID());
            if (!mgr->mirrors().is_torch_item(id)) return id;
        }
        for (CInventoryItem* it : io->inventory().m_all)
        {
            if (!it) continue;
            const u16 id = static_cast<u16>(it->object().ID());
            if (mgr->mirrors().is_torch_item(id)) continue;
            return id;
        }
        return u16(-1);
    }
}

void xrr_spike_move(const char* args)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active())
    {
        Msg("![xrRazom][possess] spike_move: no active session");
        return;
    }
    if (mgr->is_host())
    {
        Msg("![xrRazom][possess] spike_move: PEER-only — xrr_move_item is the peer-side verb "
            "(the host has xrr_transfer_item)");
        return;
    }
    if (!g_pGameLevel)
    {
        Msg("![xrRazom][possess] spike_move: no level");
        return;
    }
    CObject* actor = Level().CurrentEntity();
    if (!actor)
    {
        Msg("![xrRazom][possess] spike_move: no local actor");
        return;
    }

    const Fvector ground = spike_ground_pos(actor);

    // Explicit target: the argument is a HOST id, which is what the verb takes.
    const int want_host = (args && *args) ? std::atoi(args) : 0;
    if (want_host > 0 && want_host <= 0xFFFF)
    {
        Msg("[xrRazom][possess] spike_move: host id %d -> ground (%.2f %.2f %.2f)",
            want_host, ground.x, ground.y, ground.z);
        const bool ok = xrr_move_item(static_cast<u32>(want_host), 0xFFFFu, &ground);
        Msg("[xrRazom][possess] spike_move: %s", ok ? "MOVED" : "refused (see the line above)");
        return;
    }

    // Auto-pick: nearest mirror holding something movable.
    u16   best_mirror = u16(-1);
    u16   best_item   = u16(-1);
    float best_d2     = SPIKE_RADIUS * SPIKE_RADIUS;
    for (u16 cid : mgr->mirrors().client_ids())
    {
        CObject* m = Level().Objects.net_Find(cid);
        if (!m || m->getDestroy()) continue;
        const float d2 = m->Position().distance_to_sqr(actor->Position());
        if (d2 > best_d2) continue;
        const u16 item = spike_pick_item(mgr, m);
        if (item == u16(-1)) continue;
        best_d2     = d2;
        best_mirror = cid;
        best_item   = item;
    }

    if (best_item == u16(-1))
    {
        Msg("![xrRazom][possess] spike_move: no mirror within %.0f m is holding a movable item "
            "(stand next to one, or pass a host id explicitly)", SPIKE_RADIUS);
        return;
    }

    // The verb speaks HOST ids, which are our ids. An item whose adoption fell
    // back has none, and the spike then moves it under a number the host does
    // not know — visible in the log next to the adopt alarm for the same id.
    const u32 arg_id = best_item;

    Msg("[xrRazom][possess] spike_move: mirror local=%u at %.1f m holds local item %u "
        "(host %u) -> ground (%.2f %.2f %.2f)",
        best_mirror, std::sqrt(best_d2), best_item, arg_id, ground.x, ground.y, ground.z);

    const bool ok = xrr_move_item(arg_id, 0xFFFFu, &ground);
    Msg("[xrRazom][possess] spike_move: %s — now look at the ground on the NEXT frame; an item "
        "that vanishes a frame later means the peer-destroy exemption (duty 2) is wrong",
        ok ? "MOVED" : "refused (see the line above)");
}

// ── Lease-id promotion ────────────────────────────────────────────────

CSE_Abstract* xrr_promote_leased_id(u16 id, const XrrItemSnapshot& snap,
                                    const Fvector& pos, u32 lvid, u16 gvid,
                                    u16 parent_id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host() || !mgr->is_session_active()) return nullptr;
    if (!g_pGameLevel || !Level().Server) return nullptr;

    CALifeSimulator* alife = const_cast<CALifeSimulator*>(ai().get_alife());
    if (!alife) return nullptr;

    const u64 owner = xrr::idspace::host_lease_owner_of(id);
    if (!owner)
    {
        // An id we never leased. The peer keys every later ITEM_INTENT by it, so
        // adopt it whenever the generator says it is free; only a taken id is a
        // genuine identity loss. Both branches stay loud.
        if (Level().Server->xrr_id_is_free(id))
        {
            Msg("![xrRazom][possess] promote: id %u (%s) in no lease record but free — adopted",
                id, snap.section.c_str());
            return xrr_spawn_item_with_snapshot(alife, snap, pos, lvid, gvid, parent_id, id);
        }
        Msg("![xrRazom][possess] promote: id %u (%s) in no lease record and TAKEN on host — "
            "fresh mint, identity lost", id, snap.section.c_str());
        return xrr_spawn_item_with_snapshot(alife, snap, pos, lvid, gvid, parent_id);
    }

    // FreeID + immediate requested-path re-reserve: both run synchronously
    // inside this call on the host main tick — nothing can interleave.
    Level().Server->FreeID(id, 0);
    xrr::idspace::host_lease_consume(owner, id);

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

// ── Contention telemetry ─────────────────────────────────────────────────────
// Count the loser, never act on it: a late or duplicate intent is a clean no-op.

namespace
{
    xr_map<xr_string, u32> s_contended;   // channel → count
    u32                    s_contended_total{ 0 };

    // Who took the id: a save-resident occupant cannot be avoided by reserving
    // earlier, a level-start runtime mint can.
    u32 s_gear_taken_at_ready{ 0 };   // taken by CLIENT_READY
    u32 s_gear_taken_at_load { 0 };   // already taken the instant alife load returned
    u32 s_gear_probed_at_load{ 0 };
    u32 s_materialize_lost   { 0 };   // items that actually lost identity

    // ── ADD-promotion census (the peer-local creation seam, below) ───────────
    u32 s_promote_made     { 0 };
    u32 s_promote_elsewhere{ 0 };   // id already names an entity another channel owns
    u32 s_promote_bundle   { 0 };   // the join dump reserved it and hasn't spawned it yet
    u32 s_promote_id_taken { 0 };   // id neither leased nor free — identity unrecoverable
    u32 s_promote_failed   { 0 };   // avatar not live, or the spawn itself failed

    // Name whoever holds `id`, for the collision reports: an alife entity vs. a
    // bare generator reservation.
    void describe_id_occupant(u16 id, char* out, size_t cap)
    {
        const CALifeSimulator* alife = ai().get_alife();
        CSE_Abstract* occ = alife ? alife->objects().object(id, true) : nullptr;
        if (!occ)
        {
            xr_strcpy(out, cap, "reserved, NO entity (runtime mint or lease pool)");
            return;
        }
        xr_sprintf(out, cap, "%s spawn_id=%d parent=%u",
                   occ->s_name.c_str(),
                   occ->m_tSpawnID == ALife::_SPAWN_ID(-1) ? -1 : int(occ->m_tSpawnID),
                   occ->ID_Parent);
    }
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

    // at-load 0 with at-ready climbing = the host's own level-start mints open
    // every collision; the two matching = save-resident occupants, which only
    // the materialise fallback can help.
    Msg("[xrRazom][possess] gear-id census (%s): reserved_at_load=%u taken_at_load=%u "
        "taken_at_ready=%u not_materialised=%u",
        tag, s_gear_probed_at_load, s_gear_taken_at_load,
        s_gear_taken_at_ready, s_materialize_lost);
    s_gear_taken_at_ready = s_gear_taken_at_load = 0;
    s_gear_probed_at_load = s_materialize_lost = 0;

    // `elsewhere` is the healthy majority (an ADD whose entity another channel
    // already parked in the avatar); `id_taken` is the only identity loss and
    // must stay at 0.
    Msg("[xrRazom][possess] avatar-promote census (%s): made=%u already_owned=%u "
        "join_bundle=%u id_taken=%u failed=%u",
        tag, s_promote_made, s_promote_elsewhere, s_promote_bundle,
        s_promote_id_taken, s_promote_failed);
    s_promote_made = s_promote_elsewhere = s_promote_bundle = 0;
    s_promote_id_taken = s_promote_failed = 0;
}

// ── Avatar real inventory ────────────────────────────────────────────────────

namespace
{
    // Live possession record for one peer, one session; gear ids are re-minted
    // every join and never go on disk. `inventory` survives the HOST's own world
    // reloads; `reserved` — generator marks with no entity — is FORGOTTEN, never
    // freed, at alife load: freeing them into a rebuilt generator corrupts it.
    struct PeerPossession
    {
        std::unordered_map<u32, PeerInventoryItem> inventory;
        xr_vector<u16>                             reserved;
        // The peer's reported bootstrap frontier block (0 = not reported yet).
        // Deliberately NOT persisted: only a live peer can derive it, and a
        // stale one ratchets the lease window shut.
        u32                                        frontier_block{ 0 };
    };
    xr_map<u64, PeerPossession> s_possession;

    // avatar id → deadline while its materialized inventory comes online. Long
    // enough for a 600-item spawn burst to drain, short enough that a genuinely
    // missing weapon still reaches the fallback.
    constexpr u32 GEAR_INFLIGHT_MS = 3000;
    xr_map<u16, u32> s_gear_inflight;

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
        snap.gl_grenades    = it.gl_grenades;
        snap.upgrades.reserve(it.upgrades.size());
        for (const auto& upg : it.upgrades)
            snap.upgrades.emplace_back(upg);
        snap.se_data_blob   = it.se_data_blob;
        return snap;
    }

    // The item's live object, but only when it is still held by `avatar_id`.
    // "Held by" is decided on the SERVER entity: the CObject keeps its
    // H_Parent() a frame longer, and a peer's ITEM_INTENT DROP and the REMOVE
    // behind it land in the SAME dispatch drain.
    CInventoryItem* avatar_held_item(u16 avatar_id, u16 item_id)
    {
        if (!g_pGameLevel || avatar_id == u16(-1)) return nullptr;
        // xrr_server_entity: a transferred NPC bolt is avatar-held with no
        // registry entry.
        CSE_Abstract* se = xrr_server_entity(item_id);
        if (!se || se->ID_Parent != avatar_id) return nullptr;
        CObject* obj = Level().Objects.net_Find(item_id);
        if (!obj || obj->getDestroy()) return nullptr;
        return smart_cast<CInventoryItem*>(obj);
    }

    // The CLIENT half of the same question — see avatar_held_item.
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

    // Removes parked until the client object catches up. The deadline is a
    // detector, not a timeout to lean on: an avatar that REFUSED the take never
    // parents the object at all, and that divergence wants a name.
    struct PendingAvatarDrop { u16 avatar_id; u16 item_id; u8 reason; u32 deadline_frame; };
    xr_vector<PendingAvatarDrop> s_pending_avatar_drops;
    constexpr u32 AVATAR_DROP_WAIT_FRAMES = 4;

    void defer_avatar_drop(u16 avatar_id, u16 item_id, u8 reason)
    {
        for (const PendingAvatarDrop& p : s_pending_avatar_drops)
            if (p.item_id == item_id) return;
        s_pending_avatar_drops.push_back(
            { avatar_id, item_id, reason, Device.dwFrame + AVATAR_DROP_WAIT_FRAMES });
    }

    void drain_avatar_drops()
    {
        if (s_pending_avatar_drops.empty()) return;

        auto done = std::remove_if(s_pending_avatar_drops.begin(), s_pending_avatar_drops.end(),
            [](const PendingAvatarDrop& p)
            {
                CInventoryItem* itm = avatar_held_item(p.avatar_id, p.item_id);
                if (!itm) return true;   // re-homed or destroyed by another channel
                if (!avatar_client_holds(p.avatar_id, itm))
                {
                    if (Device.dwFrame < p.deadline_frame) return false;
                    Msg("![xrRazom][possess] avatar %u never took %s(%u) on the client — "
                        "releasing against a parent it does not have",
                        p.avatar_id, itm->object().cNameSect().c_str(), p.item_id);
                }
                release_avatar_item(p.avatar_id, itm, p.item_id, p.reason);
                return true;
            });
        s_pending_avatar_drops.erase(done, s_pending_avatar_drops.end());
    }
}

u32 xrr_peer_frontier_block(u64 netid)
{
    auto it = s_possession.find(netid);
    return it != s_possession.end() ? it->second.frontier_block : 0;
}

void xrr_note_peer_frontier(u64 netid, u32 frontier_block)
{
    if (frontier_block) s_possession[netid].frontier_block = frontier_block;
}

u32 xrr_mint_peer_gear_ids(u64 netid, PeerPlayerData& pd)
{
    // A previous LOAD_LEVEL may still hold superseded reservations. Dropped
    // BEFORE the guards below, so a mint that bails cannot strand them.
    xrr_drop_gear_reservations(netid);

    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host()) return 0;
    if (!g_pGameLevel || !Level().Server) return 0;

    PeerPossession& rec = s_possession[netid];
    rec.inventory.clear();
    rec.inventory.reserve(pd.inventory.size());
    rec.reserved.reserve(pd.inventory.size());

    for (auto& kv : pd.inventory)
    {
        const u16 id = xrr::idspace::host_mint_possession_id(rec.frontier_block);
        if (id == u16(-1))
        {
            Msg("![xrRazom][possess] gear mint: generator gave no id for %s — entry dropped",
                kv.second.section.c_str());
            continue;
        }
        PeerInventoryItem it = kv.second;
        it.peer_item_id = id;
        rec.inventory.emplace(static_cast<u32>(id), std::move(it));
        rec.reserved.push_back(id);
    }

    pd.inventory = rec.inventory;
    Msg("[xrRazom][possess] gear mint: %u shared ids for '%s' (frontier block %u)",
        (u32)rec.reserved.size(), pd.nickname.c_str(), rec.frontier_block);
    return static_cast<u32>(rec.reserved.size());
}

u32 xrr_reserve_recorded_gear_ids(u64 netid)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host()) return 0;
    if (!g_pGameLevel || !Level().Server) return 0;

    auto it_rec = s_possession.find(netid);
    if (it_rec == s_possession.end()) return 0;
    PeerPossession& rec = it_rec->second;
    if (rec.inventory.empty()) return 0;
    // This join already minted a bundle — those ids are reserved already.
    if (!rec.reserved.empty()) return 0;

    u32 taken = 0;
    rec.reserved.reserve(rec.inventory.size());
    for (const auto& kv : rec.inventory)
    {
        if (kv.first > 0xFFFFu) continue;
        const u16 id = static_cast<u16>(kv.first);
        if (!Level().Server->xrr_id_is_free(id))
        {
            // Name the squatter: taken here but free at the alife-load probe
            // means the host's own level start minted it, i.e. avoidable.
            char who[192];
            describe_id_occupant(id, who, sizeof(who));
            Msg("![xrRazom][possess] gear id %u (%s) already taken at CLIENT_READY — occupant %s",
                id, kv.second.section.c_str(), who);
            ++taken;
            ++s_gear_taken_at_ready;
            continue;
        }
        Level().Server->PerformIDgen(id);
        rec.reserved.push_back(id);
    }

    const u32 n = static_cast<u32>(rec.reserved.size());
    Msg("[xrRazom][possess] re-reserved %u recorded gear id(s) for peer %llu before the lease "
        "grant (%u already taken by the reloaded world)", n, netid, taken);
    return n;
}

u32 xrr_materialize_avatar_inventory(u64 netid, u16 avatar_id, PeerPlayerData& pd)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host() || !g_pGameLevel || !Level().Server) return 0;

    CALifeSimulator* alife = const_cast<CALifeSimulator*>(ai().get_alife());
    if (!alife) return 0;

    auto rec_it = s_possession.find(netid);
    if (rec_it == s_possession.end() || rec_it->second.inventory.empty()) return 0;
    PeerPossession& rec = rec_it->second;

    CObject* avatar = Level().Objects.net_Find(avatar_id);
    CGameObject* av_go = avatar ? smart_cast<CGameObject*>(avatar) : nullptr;
    if (!av_go)
    {
        Msg("![xrRazom][possess] materialize: avatar %u not online — peer '%s' keeps a cosmetic avatar",
            avatar_id, pd.nickname.c_str());
        return 0;
    }

    // The record is the authority for ids, not PeerDb — PeerDb is rebuilt from
    // the sidecar by every world load and its keys carry no meaning.
    pd.inventory = rec.inventory;
    xr_vector<u16> reserved;
    reserved.swap(rec.reserved);
    auto is_reserved = [&reserved](u16 id)
    {
        return std::find(reserved.begin(), reserved.end(), id) != reserved.end();
    };

    const Fvector& pos  = av_go->Position();
    const u32      lvid = av_go->ai_location().level_vertex_id();
    const u16      gvid = av_go->ai_location().game_vertex_id();

    u32 made = 0, fallback = 0;
    std::unordered_map<u32, PeerInventoryItem> rekeyed;
    rekeyed.reserve(pd.inventory.size());
    // Entries we deliberately do NOT create — their id is owned by the loaded
    // world. They stay in PeerDb at the peer's own id.
    std::unordered_map<u32, PeerInventoryItem> unaddressable;

    for (auto& kv : pd.inventory)
    {
        const u16 want = (kv.first <= 0xFFFFu) ? static_cast<u16>(kv.first) : u16(-1);
        XrrItemSnapshot snap = snapshot_of(kv.second);
        u16 request = want;

        if (want != u16(-1) && is_reserved(want))
        {
            // Our own reservation: hand it back so the requested-id spawn below
            // can re-reserve it. Both halves run on the host main tick.
            Level().Server->FreeID(want, 0);
        }
        else if (want != u16(-1) && !Level().Server->xrr_id_is_free(want))
        {
            // The recorded id is owned by the world we just loaded, and minting
            // a fresh one desynchronises the pair permanently — the peer is
            // never told the new key. So don't create it: the peer still holds
            // the item and a rejoin re-mints it into a fresh bundle.
            char who[192];
            describe_id_occupant(want, who, sizeof(who));
            Msg("![xrRazom][possess] materialize: id %u (%s) is owned by the loaded world "
                "(occupant %s) — NOT materialised; the peer keeps it, the avatar does not",
                want, snap.section.c_str(), who);
            ++fallback;
            ++s_materialize_lost;
            unaddressable.emplace(kv.first, kv.second);
            continue;
        }

        CSE_Abstract* se = xrr_spawn_item_with_snapshot(alife, snap, pos, lvid, gvid,
                                                        avatar_id, request);
        if (!se)
        {
            Msg("![xrRazom][possess] materialize: spawn(%s) into avatar %u FAILED",
                snap.section.c_str(), avatar_id);
            continue;
        }

        // Avatar-held items are never serialized — the avatar itself is
        // flCanSave=FALSE, so a saved child would dangle. PeerDb records these.
        if (CSE_ALifeObject* ao = smart_cast<CSE_ALifeObject*>(se))
            ao->m_flags.set(CSE_ALifeObject::flCanSave, FALSE);

        xrr_defer_item_props(se->ID, snap);

        PeerInventoryItem it = kv.second;
        it.peer_item_id = se->ID;
        rekeyed.emplace(static_cast<u32>(se->ID), std::move(it));
        ++made;
    }

    // Free anything reserved but not consumed above (an entry that vanished
    // from the record between LOAD_LEVEL and now — e.g. death settlement).
    for (u16 id : reserved)
        if (rec.inventory.find(static_cast<u32>(id)) == rec.inventory.end())
            Level().Server->FreeID(id, 0);

    // The RECORD follows the entities — an entry we could not create must not
    // re-materialise (or re-collide) on the next load. PeerDb keeps it at the
    // peer's own id, so ITEM_INTENT stays addressable; a fresh mint can never
    // land on `want` (it was taken), so no key collides.
    rec.inventory = rekeyed;
    for (auto& kv : unaddressable)
        rekeyed.emplace(kv.first, std::move(kv.second));
    pd.inventory.swap(rekeyed);
    if (made)
        s_gear_inflight[avatar_id] = Device.dwTimeGlobal + GEAR_INFLIGHT_MS;
    Msg("[xrRazom][possess] avatar %u ('%s') given a real inventory: %u item(s), "
        "%u not materialised (id owned by the loaded world, kept in PeerDb)",
        avatar_id, pd.nickname.c_str(), made, fallback);
    return made;
}

bool xrr_avatar_gear_pending(u16 avatar_id)
{
    auto it = s_gear_inflight.find(avatar_id);
    if (it == s_gear_inflight.end()) return false;
    if (Device.dwTimeGlobal >= it->second)
    {
        s_gear_inflight.erase(it);
        return false;
    }
    return true;
}

void xrr_drop_gear_reservations(u64 netid)
{
    auto it = s_possession.find(netid);
    if (it == s_possession.end()) return;
    PeerPossession& rec = it->second;
    if (!rec.reserved.empty())
    {
        if (g_pGameLevel && Level().Server)
            for (u16 id : rec.reserved)
                Level().Server->FreeID(id, 0);
        Msg("[xrRazom][possess] released %u un-materialized gear reservation(s) of peer %llu",
            (u32)rec.reserved.size(), netid);
        rec.reserved.clear();
    }
    // The id↔item record goes with them. The reported frontier survives: it
    // describes the peer's world, not this bundle.
    rec.inventory.clear();
}

void xrr_drop_all_gear_reservations()
{
    for (auto& kv : s_possession)
        xrr_drop_gear_reservations(kv.first);
    s_possession.clear();   // session over — the frontier goes too
}

void xrr_forget_gear_reservations()
{
    u32 n = 0;
    for (auto& kv : s_possession)
    {
        n += static_cast<u32>(kv.second.reserved.size());
        kv.second.reserved.clear();   // forget ONLY the generator marks
    }
    if (n)
        Msg("[xrRazom][possess] forgetting %u gear reservation(s) after alife load — the rebuilt "
            "generator never allocated them (id records kept for continuity)", n);
}

// Host: re-take every recorded gear id the instant the new generator exists.
// Runs from xrr_on_alife_load, the moment CALifeStorageManager::load returns —
// the generator's allocated set is then EXACTLY the save's ids, nothing else has
// minted yet, and a reservation belongs to one generator instance.
void xrr_reserve_gear_ids_at_alife_load()
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host() || !g_pGameLevel || !Level().Server) return;

    for (auto& rec_kv : s_possession)
    {
        PeerPossession& rec = rec_kv.second;
        if (rec.inventory.empty()) continue;
        // xrr_forget_gear_reservations() runs immediately before us at this same
        // seam, so `reserved` is empty and nothing here can double-reserve.
        if (!rec.reserved.empty()) continue;

        // A save load re-mints this peer's whole bundle a few statements later.
        // The recorded ids describe the world we just LEFT, so reserving them is
        // work we undo — and every one the save owns reads as a collision.
        if (xrr_host_transition().save_load_notify_pending(rec_kv.first))
        {
            Msg("[xrRazom][possess] gear ids: peer %llu is re-minting its bundle for the loaded "
                "save — %u recorded id(s) left alone", rec_kv.first, (u32)rec.inventory.size());
            continue;
        }

        u32 taken = 0;
        rec.reserved.reserve(rec.inventory.size());
        for (const auto& kv : rec.inventory)
        {
            if (kv.first > 0xFFFFu) continue;
            const u16 id = static_cast<u16>(kv.first);
            if (!Level().Server->xrr_id_is_free(id))
            {
                // Save-resident: the loaded world legitimately owns this id.
                // Unavoidable by ordering — the materialise fallback handles it.
                ++taken;
                ++s_gear_taken_at_load;
                if (taken <= 8)
                {
                    char who[192];
                    describe_id_occupant(id, who, sizeof(who));
                    Msg("![xrRazom][possess] gear id %u (%s) already taken AT ALIFE LOAD — occupant %s",
                        id, kv.second.section.c_str(), who);
                }
                continue;
            }
            Level().Server->PerformIDgen(id);
            rec.reserved.push_back(id);
            ++s_gear_probed_at_load;
        }
        Msg("[xrRazom][possess] gear ids re-taken at alife load: peer %llu — %u reserved, "
            "%u already owned by the loaded save", rec_kv.first,
            (u32)rec.reserved.size(), taken);
    }
}

// Named, not silent: a refusal is the difference between a clean sidecar and a
// phantom, so the first few say which item and which seam refused it.
static u32 s_anim_prop_lines = 0;
static constexpr u32 XRR_ANIM_PROP_MAX_LINES = 8;

static void note_anim_prop(pcstr seam, pcstr section, u16 id)
{
    if (s_anim_prop_lines >= XRR_ANIM_PROP_MAX_LINES) return;
    ++s_anim_prop_lines;
    Msg("[xrRazom][possess] %s: %s(%u) is a use-animation prop — not tracked", seam, section, id);
}

void xrr_record_avatar_item(u64 netid, u16 avatar_id, u16 item_id,
                            const PeerInventoryItem& item)
{
    if (xrr_section_is_anim_prop(item.section.c_str()))
    {
        note_anim_prop("record", item.section.c_str(), item_id);
        return;
    }

    // Only what the avatar physically holds: a container/trade/gift ADD names an
    // id with no host entity behind it, and the next materialise would spawn one.
    if (!avatar_held_item(avatar_id, item_id)) return;

    auto rec_it = s_possession.find(netid);
    if (rec_it == s_possession.end()) return;

    PeerInventoryItem copy = item;
    copy.peer_item_id = item_id;
    rec_it->second.inventory[static_cast<u32>(item_id)] = std::move(copy);
}

// ── The peer-local creation seam (ITEM_INTENT ADD) ──────────────────────────
//
// The PEER creating an item inside its OWN inventory — a `menu_scope` detach,
// crafting, disassembly, an unload spill, a quest reward — is the one case
// neither the equip channel nor the host's own creations cover. ITEM_SPAWN to
// the other peers is NOT sent from here: the spawn below broadcasts it already.
bool xrr_promote_peer_item_into_avatar(u64 netid, u16 avatar_id, u16 item_id,
                                       const XrrItemSnapshot& snap,
                                       const PeerInventoryItem& item)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host() || !g_pGameLevel || !Level().Server) return false;
    if (avatar_id == u16(-1) || item_id == u16(-1) || snap.section.empty()) return false;
    if (!ai().get_alife()) return false;

    // The prop lives and dies inside the peer's own animation; a host copy would
    // only have to be consumed or torn down later.
    if (xrr_section_is_anim_prop(snap.section.c_str()))
    {
        note_anim_prop("avatar-promote", snap.section.c_str(), item_id);
        return false;
    }

    // The id already names an entity: this ADD is the record half of a channel
    // that owns the entity half. Promoting would mint a second copy.
    if (xrr_server_entity(item_id))
    {
        ++s_promote_elsewhere;
        return false;
    }

    // Between LOAD_LEVEL and CLIENT_READY the join bundle's ids are bare
    // generator reservations, indistinguishable below from a squatted id; the
    // peer's restore-sweep ADDs land in that gap. Keyed on the RESERVATION, not
    // on xrr_avatar_gear_pending, which a successful promotion also arms.
    {
        auto rec = s_possession.find(netid);
        if (rec != s_possession.end())
        {
            const xr_vector<u16>& rsv = rec->second.reserved;
            if (std::find(rsv.begin(), rsv.end(), item_id) != rsv.end())
            {
                ++s_promote_bundle;
                return false;
            }
        }
    }

    // Identity or nothing: xrr_promote_leased_id's fresh-mint fallback is
    // useless here, since the peer keys every later ITEM_INTENT by ITS id and an
    // entity at another one is unreachable for the session. PeerDb-only is better.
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

    CSE_Abstract* se = xrr_promote_leased_id(item_id, snap, av_go->Position(),
                                             av_go->ai_location().level_vertex_id(),
                                             av_go->ai_location().game_vertex_id(),
                                             avatar_id);
    if (!se)
    {
        ++s_promote_failed;
        return false;
    }

    // Avatar-held items are never serialized — the avatar itself is
    // flCanSave=FALSE, so a saved child would dangle.
    if (CSE_ALifeObject* ao = smart_cast<CSE_ALifeObject*>(se))
        ao->m_flags.set(CSE_ALifeObject::flCanSave, FALSE);

    xrr_defer_item_props(se->ID, snap);

    // Written HERE, not through xrr_record_avatar_item: Process_spawn only
    // QUEUES the client object, so that function's avatar_held_item guard reads
    // false for another tick and would drop the entry. Guarded on an existing
    // record — no record means no live possession for this peer yet.
    if (auto rec_it = s_possession.find(netid); rec_it != s_possession.end())
    {
        PeerInventoryItem& slot = rec_it->second.inventory[static_cast<u32>(item_id)];
        slot                = item;
        slot.peer_item_id   = item_id;
    }

    // Same window the materialise arms: until the queued client object exists,
    // the weapon-arm drain must not read the avatar as empty-handed.
    s_gear_inflight[avatar_id] = Device.dwTimeGlobal + GEAR_INFLIGHT_MS;

    ++s_promote_made;
    Msg("[xrRazom][possess] avatar-promote: %s(%u) created by the peer in its own inventory "
        "-> real entity inside avatar %u", snap.section.c_str(), item_id, avatar_id);
    return true;
}

void xrr_forget_avatar_item(u64 netid, u16 item_id)
{
    auto rec_it = s_possession.find(netid);
    if (rec_it == s_possession.end()) return;
    rec_it->second.inventory.erase(static_cast<u32>(item_id));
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

bool xrr_destroy_avatar_item(u16 avatar_id, u16 item_id, u8 reason)
{
    CInventoryItem* itm = avatar_held_item(avatar_id, item_id);
    if (!itm) return false;   // already re-homed by another channel, or never ours

    // The release detaches through the CLIENT object (CActor::OnEvent reads
    // H_Parent()), so a removal issued in the same dispatch drain as the pickup
    // is refused with "tries to reject item that has no parent".
    if (!avatar_client_holds(avatar_id, itm))
    {
        defer_avatar_drop(avatar_id, item_id, reason);
        return true;   // the avatar does hold it — this is not the caller's no-op
    }

    release_avatar_item(avatar_id, itm, item_id, reason);
    return true;
}

// ── Host-side party consume ───────────────────────────────

static bool section_is_anim_prop_uncached(pcstr section)
{
    if (!pSettings->section_exist(section)) return false;
    // Vanilla's `anim_item` means "an NPC's prop, keep it off corpses", which
    // coincides with "transient" for every section but the bolt — real
    // persistent gear whose only peer-side persistence is PeerDb
    // (CSE_ALifeItemBolt::can_save() is false).
    if (xrr_section_is_bolt(section)) return false;
    return pSettings->line_exist(section, "anim_item")
        && pSettings->r_bool(section, "anim_item");
}

bool xrr_section_is_anim_prop(pcstr section)
{
    if (!section || !section[0]) return false;
    // Memoised, keyed to the pSettings instance rather than to startup:
    // reload_system_ini() rebuilds it from Lua mid-level (GAMMA reaches that
    // from the options screen on a language change).
    static std::unordered_map<xr_string, bool> s_verdict;
    static const CInifile* s_parsed_from = nullptr;
    if (s_parsed_from != pSettings)
    {
        s_verdict.clear();
        s_parsed_from = pSettings;
    }
    auto it = s_verdict.find(section);
    if (it == s_verdict.end())
        it = s_verdict.emplace(section, section_is_anim_prop_uncached(section)).first;
    return it->second;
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
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host()) return;

    const u64 netid = mgr->dummies().peer_netid(avatar_id);
    if (netid == 0) return;

    xrr_forget_avatar_item(netid, item_id);

    XrrPlayerManager* pm = mgr->get_player_manager();
    if (!pm) return;
    const xr_string nick = pm->peer_nickname(netid);
    if (!nick.empty())
        mgr->peer_db().on_item_remove(nick.c_str(), static_cast<u32>(item_id));
}

// What one entity is worth in the unit `multiuse` selects. The LIVE object wins
// over the record, which is only as fresh as the peer's last MUTATE.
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

u16 xrr_consume_party_section(pcstr section, u16 want)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host() || !g_pGameLevel || !section || !section[0] || want == 0)
        return 0;

    const bool multiuse = xrr_section_is_multiuse(section);
    u16 taken           = 0;
    u32 unreachable     = 0;
    u32 candidates_seen = 0;
    u32 overshoot       = 0;

    // Collect from EVERY connected peer BEFORE taking anything: releasing
    // re-enters this machinery (the destroy hook edits PeerDb), so no mutation
    // may happen while a peer_db iteration is live — and which instance to take
    // is a decision across the whole party, not per peer.
    struct Cand
    {
        u16       id;
        u16       units;
        u64       netid;
        xr_string nick;   // copied, not referenced: the take loop mutates PeerDb
    };
    xr_vector<Cand> cands;

    for (auto& kv : mgr->peer_db())
    {
        PeerPlayerData& pd = kv.second;
        if (!pd.connected) continue;

        const u32 avatar32 = mgr->dummies().host_id(pd.netid);
        if (avatar32 == 0 || avatar32 == u32(u16(-1))) continue;
        const u16 avatar_id = static_cast<u16>(avatar32);

        for (const auto& item_kv : pd.inventory)
        {
            const PeerInventoryItem& rec = item_kv.second;
            if (xr_strcmp(rec.section.c_str(), section) != 0) continue;
            const u16 id = static_cast<u16>(item_kv.first);
            CInventoryItem* itm = avatar_held_item(avatar_id, id);
            if (!itm)
            {
                // Recorded but not inside the avatar: the materialise left it in
                // the record only, so there is no host entity to destroy.
                ++unreachable;
                continue;
            }
            cands.push_back({ id, consume_units_of(itm, rec, multiuse),
                              pd.netid, kv.first });
            ++candidates_seen;   // what the party HOLDS, party-wide
        }
    }

    // Smallest first, across the whole party, so the instance that overshoots is
    // the smallest one that can — and a nearly-spent item goes before a fresh one.
    std::sort(cands.begin(), cands.end(),
              [](const Cand& a, const Cand& b) { return a.units < b.units; });

    for (const Cand& c : cands)
    {
        if (taken >= want) break;

        // A partially-used instance is never SPLIT — that needs a host→peer
        // STATE fact aimed at an item in the peer's own hands, a second duty-7
        // relaxation. So the last instance OVERSHOOTS rather than being skipped:
        // skipping lets the task complete while the peer keeps the item.
        if (taken + c.units > want)
            overshoot += (taken + c.units) - want;

        // Normally already open around the on_complete replay; re-armed so the
        // executor is also correct from a dialog effect or an on_cancel.
        xrr_arm_quest_consume_window();
        xrr_release_entity(c.id);

        // The peer's own echo cleans these a round trip later; drop them now so
        // a second consume this frame cannot count a destroyed entity.
        xrr_forget_avatar_item(c.netid, c.id);
        mgr->peer_db().on_item_remove(c.nick.c_str(), c.id);

        taken = static_cast<u16>(taken + c.units);
    }

    const pcstr unit = multiuse ? "uses" : "items";
    Msg("[xrRazom][possess] party consume %s: asked=%u took=%u unit=%s candidates=%u "
        "unreachable=%u overshoot=%u", section, want, taken, unit, candidates_seen,
        unreachable, overshoot);

    if (candidates_seen == 0 && unreachable == 0)
    {
        // The backstop asks for every quest section on every completion, so
        // "already removed, or no peer carried one" is ordinary, not a fault.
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
        // Expected when an instance is larger than the remainder; vanilla would
        // hand back the difference, we cannot yet.
        Msg("[xrRazom][possess] party consume %s: took %u extra %s — the last "
            "instance could not be split, no change given", section, overshoot, unit);
    }
    return taken;
}

void xrr_mutate_avatar_item(u16 avatar_id, u16 item_id, u16 field_mask,
                            const PeerInventoryItem& diff)
{
    // SLOT / PLACE are the avatar's ONLY un-applied fields (see below) and the
    // bulk of the traffic, so a slot-only mutate skips the round trip entirely.
    if (0 == (field_mask & ~u16(INV_F_SLOT | INV_F_PLACE))) return;

    CInventoryItem* itm = avatar_held_item(avatar_id, item_id);
    if (!itm) return;

    const CALifeSimulator* alife = ai().get_alife();
    CSE_Abstract* se = alife ? alife->objects().object(item_id, true) : nullptr;
    if (!se) return;

    // Merge onto current state, then reuse the refresh helper: it writes BOTH
    // representations. No local blob: the diff's replaces it or the field is
    // absent, and a captured one would only be re-applied to itself — a Lua
    // capture plus every declared hook, on each condition tick.
    XrrItemSnapshot snap = XrrItemSnapshot::from_item(itm, /*with_se_data=*/false);
    xrr_merge_inv_fields(field_mask, diff, snap);

    // SLOT / PLACE are deliberately NOT applied: the equip channel owns the
    // avatar's visible loadout and slots the active item itself.
    xrr_apply_item_refresh(se, itm, snap);
}

// ── InvFieldMask wire codec + the ITEM_STATE apply ───────────────
// One field order, two directions: an edit here changes BOTH ITEM_INTENT MUTATE
// and ITEM_STATE.

void xrr_merge_inv_fields(u16 field_mask, const PeerInventoryItem& diff,
                          XrrItemSnapshot& snap)
{
    if (field_mask & INV_F_CONDITION)      snap.condition      = diff.condition;
    if (field_mask & INV_F_COUNT)          snap.ammo_count     = diff.count;
    if (field_mask & INV_F_AMMO_ELAPSED)   snap.ammo_elapsed   = diff.ammo_elapsed;
    if (field_mask & INV_F_AMMO_TYPE)      snap.ammo_type      = diff.ammo_type;
    if (field_mask & INV_F_GL_GRENADES)    snap.gl_grenades    = diff.gl_grenades;
    if (field_mask & INV_F_ADDON_STATE)    snap.addon_state    = diff.addon_state;
    if (field_mask & INV_F_REMAINING_USES) snap.remaining_uses = diff.remaining_uses;
    if (field_mask & INV_F_UPGRADES)
    {
        snap.upgrades.clear();
        snap.upgrades.reserve(diff.upgrades.size());
        for (const auto& upg : diff.upgrades)
            snap.upgrades.emplace_back(upg);
    }
    if (field_mask & INV_F_SE_DATA)        snap.se_data_blob   = diff.se_data_blob;
}

bool xrr_read_inv_fields(XrrReader& rd, u16 field_mask, PeerInventoryItem& out)
{
    if (field_mask & INV_F_CONDITION)      out.condition      = rd.r_f32();
    if (field_mask & INV_F_COUNT)          out.count          = rd.r_u16();
    if (field_mask & INV_F_AMMO_ELAPSED)   out.ammo_elapsed   = rd.r_u16();
    if (field_mask & INV_F_ADDON_STATE)    out.addon_state    = rd.r_u8();
    if (field_mask & INV_F_SLOT)           out.slot           = rd.r_u8();
    if (field_mask & INV_F_PLACE)          out.place          = rd.r_u8();
    if (field_mask & INV_F_REMAINING_USES) out.remaining_uses = rd.r_u8();
    if (field_mask & INV_F_UPGRADES)
    {
        const u8 n = rd.r_u8();
        out.upgrades.reserve(n);
        for (u8 i = 0; i < n && rd.good(); ++i)
        {
            XrrStrView sv = rd.r_str();
            out.upgrades.emplace_back(sv.ptr, sv.len);
        }
    }
    if (field_mask & INV_F_AMMO_TYPE)      out.ammo_type      = rd.r_u8();
    // GL_GRENADES after AMMO_TYPE, before the variable-length blob, despite its
    // higher bit (0x400 vs SE_DATA's 0x200) — no message combines the two.
    if (field_mask & INV_F_GL_GRENADES)    out.gl_grenades    = rd.r_u8();
    if (field_mask & INV_F_SE_DATA)
    {
        if (!xrr_read_se_blob_field(rd, out.se_data_blob)) return false;
    }
    return rd.good();
}

void xrr_write_inv_fields(XrrWriter& w, u16 field_mask, const XrrItemSnapshot& src)
{
    if (field_mask & INV_F_CONDITION)      w.w_f32(src.condition);
    if (field_mask & INV_F_COUNT)          w.w_u16(static_cast<u16>(src.ammo_count));
    if (field_mask & INV_F_AMMO_ELAPSED)   w.w_u16(static_cast<u16>(src.ammo_elapsed));
    if (field_mask & INV_F_ADDON_STATE)    w.w_u8(src.addon_state);
    // SLOT / PLACE are never written by ITEM_STATE, but the reader still knows
    // them because ITEM_INTENT sends them.
    if (field_mask & INV_F_REMAINING_USES) w.w_u8(src.remaining_uses);
    if (field_mask & INV_F_UPGRADES)
    {
        const u8 n = src.upgrades.size() < 255 ? static_cast<u8>(src.upgrades.size()) : u8(255);
        w.w_u8(n);
        for (u8 i = 0; i < n; ++i)
            w.w_str(src.upgrades[i].c_str());
    }
    if (field_mask & INV_F_AMMO_TYPE)      w.w_u8(src.ammo_type);
    if (field_mask & INV_F_GL_GRENADES)    w.w_u8(src.gl_grenades);
    if (field_mask & INV_F_SE_DATA)        xrr_write_se_blob_field(w, src.se_data_blob);
}

u16 xrr_inv_fields_diff(const XrrItemSnapshot& before, const XrrItemSnapshot& after)
{
    u16 mask = 0;
    if (before.condition      != after.condition)      mask |= INV_F_CONDITION;
    if (before.ammo_count     != after.ammo_count)     mask |= INV_F_COUNT;
    if (before.ammo_elapsed   != after.ammo_elapsed)   mask |= INV_F_AMMO_ELAPSED;
    if (before.addon_state    != after.addon_state)    mask |= INV_F_ADDON_STATE;
    if (before.remaining_uses != after.remaining_uses) mask |= INV_F_REMAINING_USES;
    if (before.upgrades       != after.upgrades)       mask |= INV_F_UPGRADES;
    if (before.ammo_type      != after.ammo_type)      mask |= INV_F_AMMO_TYPE;
    if (before.gl_grenades    != after.gl_grenades)    mask |= INV_F_GL_GRENADES;
    if (!before.se_data_blob.empty() && !after.se_data_blob.empty()
        && before.se_data_blob != after.se_data_blob)
        mask |= INV_F_SE_DATA;
    return mask;
}

bool xrr_apply_item_state(u16 item_id, u16 field_mask, const PeerInventoryItem& diff)
{
    // SLOT / PLACE never cross this way — same rule as xrr_mutate_avatar_item.
    field_mask &= ~u16(INV_F_SLOT | INV_F_PLACE);
    if (!field_mask || !g_pGameLevel) return false;

    // xrr_server_entity, not the registry: the engine's non-alife NPC bolt has
    // no registry entry.
    CSE_Abstract* se = xrr_server_entity(item_id);
    if (!se || !smart_cast<CSE_ALifeItem*>(se))
        return false;   // class guard — a creature/world object at this id survives

    // The local actor's own items are peer-authoritative — ITEM_INTENT reports
    // them upward and a host fact would fight that report.
    if (CObject* me = Level().CurrentEntity())
        if (se->ID_Parent == me->ID())
            return false;

    CObject* obj = Level().Objects.net_Find(item_id);
    CInventoryItem* itm = (obj && !obj->getDestroy()) ? smart_cast<CInventoryItem*>(obj) : nullptr;

    // Live object when there is one (richer: remaining_uses, canonical GL),
    // otherwise the CSE — an item in an offline container has no CObject. No
    // local blob, as in xrr_mutate_avatar_item.
    XrrItemSnapshot snap = itm ? XrrItemSnapshot::from_item(itm, /*with_se_data=*/false)
                               : xrr_item_snapshot_of_se(se, /*with_se_data=*/false);
    xrr_merge_inv_fields(field_mask, diff, snap);
    xrr_apply_item_refresh(se, itm, snap);
    return true;
}

// ── Deferred materialisation + death settlement ─────────────────────────────

namespace
{
    struct PendingSettle { u16 item_id; u64 netid; u32 frame; };
    xr_vector<PendingSettle> s_pending_settles;

    // Avatars whose inventory is waiting for their client object to exist.
    struct PendingMaterialize { u64 netid; u16 avatar_id; u32 deadline; };
    xr_vector<PendingMaterialize> s_pending_materialize;

    // Generous: the avatar's spawn event lands within a frame or two, but a join
    // drain can be busy. A miss is loud, not silent.
    constexpr u32 MATERIALIZE_TIMEOUT_MS = 15000;
}

void xrr_queue_avatar_materialize(u64 netid, u16 avatar_id)
{
    for (auto& e : s_pending_materialize)
        if (e.netid == netid) { e.avatar_id = avatar_id; e.deadline = Device.dwTimeGlobal + MATERIALIZE_TIMEOUT_MS; return; }
    s_pending_materialize.push_back({ netid, avatar_id, Device.dwTimeGlobal + MATERIALIZE_TIMEOUT_MS });
    // Arm the fallback-suppression window NOW, not at materialise time: the
    // weapon-arm drain would otherwise fallback-spawn the active weapon while
    // we are still waiting.
    s_gear_inflight[avatar_id] = Device.dwTimeGlobal + MATERIALIZE_TIMEOUT_MS + GEAR_INFLIGHT_MS;
}

void xrr_note_avatar_item_reject(u16 item_id, u16 parent_id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host() || !mgr->is_session_active()) return;
    if (!xrr_is_player_dummy(parent_id)) return;

    // Only a DEAD avatar settles: a live peer moving its own gear is ordinary
    // churn, reported over ITEM_INTENT by the peer itself.
    CObject* av = g_pGameLevel ? Level().Objects.net_Find(parent_id) : nullptr;
    CEntityAlive* alive = av ? smart_cast<CEntityAlive*>(av) : nullptr;
    if (!alive || alive->g_Alive()) return;

    const u64 netid = mgr->dummies().peer_netid(parent_id);
    if (!netid) return;

    s_pending_settles.push_back({ item_id, netid, Device.dwFrame });
}

void xrr_tick_possession()
{
    XrrNetManager* mgr = XrrNetManager::get();

    // ── Removes waiting on the client object's parent ───────────────────────
    drain_avatar_drops();

    // ── Deferred avatar materialisation ─────────────────────────────────────
    if (!s_pending_materialize.empty() && mgr && g_pGameLevel)
    {
        auto done = std::remove_if(s_pending_materialize.begin(), s_pending_materialize.end(),
            [mgr](const PendingMaterialize& p)
            {
                CObject* av = Level().Objects.net_Find(p.avatar_id);
                if (!av || av->getDestroy())
                {
                    if (Device.dwTimeGlobal < p.deadline) return false;   // keep waiting
                    Msg("![xrRazom][possess] materialize: avatar %u never came online — "
                        "peer keeps a cosmetic avatar this session", p.avatar_id);
                    return true;
                }
                xr_string nick = mgr->get_player_manager()->peer_nickname(p.netid);
                PeerPlayerData* pd = nick.empty() ? nullptr : mgr->peer_db().find(nick.c_str());
                if (!pd)
                {
                    Msg("![xrRazom][possess] materialize: no PeerDb entry for peer %llu — skipped", p.netid);
                    return true;
                }
                xrr_materialize_avatar_inventory(p.netid, p.avatar_id, *pd);
                return true;
            });
        s_pending_materialize.erase(done, s_pending_materialize.end());
    }

    // ── Death settlement ────────────────────────────────────────────────────
    if (s_pending_settles.empty()) return;

    const CALifeSimulator* alife = ai().get_alife();

    auto dead = std::remove_if(s_pending_settles.begin(), s_pending_settles.end(),
        [&](const PendingSettle& p)
        {
            if (p.frame >= Device.dwFrame) return false;   // decide next frame
            if (!mgr || !alife) return true;

            // Survived the frame → genuinely looted off the corpse. Gone → the
            // rejoin GE_DESTROY cascade tore the avatar down; the record stays.
            if (!alife->objects().object(p.item_id, true))
                return true;

            xr_string nick = mgr->get_player_manager()->peer_nickname(p.netid);
            if (nick.empty()) return true;
            PeerPlayerData* pd = mgr->peer_db().find(nick.c_str());
            if (!pd) return true;

            auto it = pd->inventory.find(static_cast<u32>(p.item_id));
            if (it == pd->inventory.end()) return true;
            Msg("[xrRazom][possess] settlement: %s(%u) looted off '%s' corpse — PeerDb entry erased",
                it->second.section.c_str(), p.item_id, nick.c_str());
            pd->inventory.erase(it);
            return true;
        });
    s_pending_settles.erase(dead, s_pending_settles.end());
}

// Session ids against Device deadlines that keep advancing: a survivor is
// already expired next session and would act on whatever now answers to those
// recycled ids.
void xrr_possession_clear_pending()
{
    s_pending_avatar_drops.clear();
    s_pending_materialize.clear();
    s_pending_settles.clear();
    s_gear_inflight.clear();
}

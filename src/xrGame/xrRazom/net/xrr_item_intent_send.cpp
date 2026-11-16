#include "stdafx.h"
#include "pch_script.h"
#include "xrr_net_manager.h"
#include "xrr_item_intent_send.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_engine_bridge.h"
#include "../sync/xrr_container_intent.h"
#include "../sync/xrr_entity_release.h"
#include "../sync/xrr_trade_sync.h"
#include "../sync/xrr_send_to_peer.h"
#include "../sync/xrr_possession.h"
#include "../sync/xrr_item_facts.h"
#include "../sync/xrr_item_facts_host.h"
#include "../sync/xrr_item_snapshot.h"
#include "../sync/xrr_item_se_data.h"
#include "../player/xrr_player_sync.h"
#include "Level.h"
#include "ai_space.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "xrServer_Objects_ALife.h"
#include "xrServer_Objects_ALife_Items.h"
#include "inventory_item.h"
#include "InventoryOwner.h"
#include "PhysicsShellHolder.h"
#include "ai_object_location.h"
#include "Actor.h"
#include <unordered_map>
#include <steam/isteamnetworkingsockets.h>
#include "eatable_item.h"
#include "WeaponAmmo.h"
#include "WeaponMagazinedWGrenade.h"

static void send_item_drop(XrrNetManager* mgr, const XrrItemSnapshot& snap, float x, float y,
                           float z, u32 lvid, u16 gvid, u32 shared_id)
{
    XrrWriter w;
    w.w_u8(XRR_INTENT_DROP);
    w.w_f32(x); w.w_f32(y); w.w_f32(z);
    w.w_u32(lvid);
    w.w_u16(gvid);
    w.w_u32(shared_id);
    // Variable length, so last.
    snap.write(w);
    mgr->send_up_or_fanout(XrrMsgType::ITEM_INTENT, w.buf);
}

void xrr_item_intent_pickup(XrrNetManager* mgr, pcstr section, float x, float y, float z,
                            u32 shared_id)
{
    XrrWriter w;
    w.w_u8(XRR_INTENT_TAKE_GROUND);
    w.w_str(section);
    w.w_f32(x); w.w_f32(y); w.w_f32(z);
    w.w_u32(shared_id);
    mgr->send_up_or_fanout(XrrMsgType::ITEM_INTENT, w.buf);
}

// Delta-inventory senders, peer -> host

static bool xrr_inv_send_ready(XrrNetManager* mgr)
{
    return mgr && mgr->is_session_active() && !mgr->is_host();
}

// Field payloads that follow must be written in ascending mask-bit order.
static bool xrr_begin_inv_mutate(XrrNetManager* mgr, XrrWriter& w, u32 peer_item_id, u16 mask)
{
    if (!xrr_inv_send_ready(mgr)) return false;
    w.w_u8(XRR_INTENT_MUTATE);
    w.w_u32(peer_item_id);
    w.w_u16(mask);
    return true;
}

static void send_inv_item_add(XrrNetManager* mgr, u32 peer_item_id, const XrrItemSnapshot& snap,
                              u8 slot, u8 place)
{
    if (!xrr_inv_send_ready(mgr)) return;
    XrrWriter w;
    w.w_u8(XRR_INTENT_ADD);
    w.w_u32(peer_item_id);
    snap.write(w);
    w.w_u8(slot);
    w.w_u8(place);
    mgr->send_to_host_reliable(XrrMsgType::ITEM_INTENT, w.buf);
}

static void send_inv_item_remove(XrrNetManager* mgr, u32 peer_item_id, u8 reason)
{
    if (!xrr_inv_send_ready(mgr)) return;
    XrrWriter w;
    w.w_u8(XRR_INTENT_REMOVE);
    w.w_u32(peer_item_id);
    w.w_u8(reason);             // XrrInvRemoveReason
    mgr->send_to_host_reliable(XrrMsgType::ITEM_INTENT, w.buf);
}

static void send_inv_item_mutate_condition(XrrNetManager* mgr, u32 peer_item_id, float condition)
{
    XrrWriter w;
    if (!xrr_begin_inv_mutate(mgr, w, peer_item_id, INV_F_CONDITION)) return;
    w.w_f32(condition);
    mgr->send_to_host_reliable(XrrMsgType::ITEM_INTENT, w.buf);
}

static void send_inv_item_mutate_count(XrrNetManager* mgr, u32 peer_item_id, u16 count)
{
    XrrWriter w;
    if (!xrr_begin_inv_mutate(mgr, w, peer_item_id, INV_F_COUNT)) return;
    w.w_u16(count);
    mgr->send_to_host_reliable(XrrMsgType::ITEM_INTENT, w.buf);
}

static void send_inv_item_mutate_ammo(XrrNetManager* mgr, u32 peer_item_id, u16 ammo_elapsed, u8 ammo_type)
{
    XrrWriter w;
    if (!xrr_begin_inv_mutate(mgr, w, peer_item_id, INV_F_AMMO_ELAPSED | INV_F_AMMO_TYPE)) return;
    w.w_u16(ammo_elapsed);
    w.w_u8(ammo_type);
    mgr->send_to_host_reliable(XrrMsgType::ITEM_INTENT, w.buf);
}

static void send_inv_item_mutate_gl(XrrNetManager* mgr, u32 peer_item_id, u8 gl_grenades)
{
    XrrWriter w;
    if (!xrr_begin_inv_mutate(mgr, w, peer_item_id, INV_F_GL_GRENADES)) return;
    w.w_u8(gl_grenades);        // underbarrel GL packed byte (type<<6 | count)
    mgr->send_to_host_reliable(XrrMsgType::ITEM_INTENT, w.buf);
}

static void send_inv_item_mutate_addon_state(XrrNetManager* mgr, u32 peer_item_id, u8 addon_state)
{
    XrrWriter w;
    if (!xrr_begin_inv_mutate(mgr, w, peer_item_id, INV_F_ADDON_STATE)) return;
    w.w_u8(addon_state);
    // The bitfield says "a scope"; the index says which one.
    CObject* o = Level().Objects.net_Find(static_cast<u16>(peer_item_id));
    CWeapon* wpn = smart_cast<CWeapon*>(o);
    w.w_u8(wpn ? wpn->m_cur_scope : u8(0));
    mgr->send_to_host_reliable(XrrMsgType::ITEM_INTENT, w.buf);
}

static void send_inv_item_mutate_slot_place(XrrNetManager* mgr, u32 peer_item_id, u8 slot, u8 place)
{
    XrrWriter w;
    if (!xrr_begin_inv_mutate(mgr, w, peer_item_id, INV_F_SLOT | INV_F_PLACE)) return;
    w.w_u8(slot);
    w.w_u8(place);
    mgr->send_to_host_reliable(XrrMsgType::ITEM_INTENT, w.buf);
}

static void send_inv_item_mutate_remaining_uses(XrrNetManager* mgr, u32 peer_item_id, u8 remaining_uses)
{
    XrrWriter w;
    if (!xrr_begin_inv_mutate(mgr, w, peer_item_id, INV_F_REMAINING_USES)) return;
    w.w_u8(remaining_uses);
    mgr->send_to_host_reliable(XrrMsgType::ITEM_INTENT, w.buf);
}

static void send_inv_item_mutate_upgrades(XrrNetManager* mgr, u32 peer_item_id,
                                          const xr_vector<xr_string>& upgrades)
{
    XrrWriter w;
    if (!xrr_begin_inv_mutate(mgr, w, peer_item_id, INV_F_UPGRADES)) return;
    const u8 n = upgrades.size() < 255 ? static_cast<u8>(upgrades.size()) : u8(255);
    w.w_u8(n);
    for (u8 i = 0; i < n; ++i)
        w.w_str(upgrades[i].c_str());
    mgr->send_to_host_reliable(XrrMsgType::ITEM_INTENT, w.buf);
}

static void send_inv_item_mutate_se(XrrNetManager* mgr, u32 peer_item_id, const xr_vector<u8>& se_blob)
{
    XrrWriter w;
    if (!xrr_begin_inv_mutate(mgr, w, peer_item_id, INV_F_SE_DATA)) return;
    xrr_write_se_blob_field(w, se_blob);
    mgr->send_to_host_reliable(XrrMsgType::ITEM_INTENT, w.buf);
}

// Engine bridge: item drop / pickup

void xrr_on_actor_item_drop(CInventoryItem* item)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active()) return;

    if (mgr->is_host()) return;

    CObject* actor = Level().CurrentEntity();
    if (!actor) return;

    // Also fires for a peer avatar (a CActor). H_Parent may already be cleared
    // at drop time, so only a known non-actor owner is skipped.
    if (CObject* parent = item->object().H_Parent())
        if (Actor() && parent->ID() != Actor()->ID()) return;

    pcstr section = item->object().cNameSect().c_str();
    if (!section || !section[0]) return;

    const u16 obj_id       = item->object().ID();
    const u32 peer_item_id = static_cast<u32>(obj_id);

    // Grounding a cform-less section crashes the host in Feel::Vision::o_new, and a
    // transient one is gone before the host could track it.
    if (xrr_section_is_untracked(section)) return;

    // The engine ejects an emptied eatable or ammo box via SetDropManual:
    // inventory churn, not a ground drop.
    if (CEatableItem* eat = item->cast_eatable_item())
    {
        if (eat->Empty())
        {
            send_inv_item_remove(mgr, peer_item_id, XRR_INV_RM_CONSUMED);
            return;
        }
    }

    if (CWeaponAmmo* ammo = smart_cast<CWeaponAmmo*>(&item->object()))
    {
        if (ammo->m_boxCurr == 0)
        {
            send_inv_item_remove(mgr, peer_item_id, XRR_INV_RM_DEPLETED);
            return;
        }
    }

    // A drop callback released the item before this hook ran (vanilla money on take),
    // even inside a transfer window. The drop's reject had already cleared its parent,
    // so the release hook sent no REMOVE.
    if (xrr_server_entity_lost(&item->object()))
    {
        send_inv_item_remove(mgr, peer_item_id, XRR_INV_RM_DEPLETED);
        return;
    }

    // Moves to another owner: the channel that moved it already carries the move.
    if (xrr_is_trade_transfer(obj_id) || xrr_is_container_transfer(obj_id))
    {
        send_inv_item_remove(mgr, peer_item_id, XRR_INV_RM_TRANSFERRED);
        return;
    }

    if (xrr_is_send_to_peer_transfer(obj_id))
    {
        send_inv_item_remove(mgr, peer_item_id, XRR_INV_RM_TRANSFERRED);
        return;
    }

    if (xrr_verb_is_moving_own_item(obj_id))
    {
        send_inv_item_remove(mgr, peer_item_id, XRR_INV_RM_TRANSFERRED);
        return;
    }

    const Fvector& pos = actor->Position();
    CGameObject* go = smart_cast<CGameObject*>(actor);
    u32 lvid = go ? go->ai_location().level_vertex_id() : 0;
    u16 gvid = go ? go->ai_location().game_vertex_id() : 0;

    send_item_drop(mgr, XrrItemSnapshot::from_item(item), pos.x, pos.y, pos.z,
                              lvid, gvid, peer_item_id);

    // DROP precedes this on the same reliable lane, so the host has already
    // re-parented the entity to the world and the REMOVE destroys nothing.
    send_inv_item_remove(mgr, peer_item_id, XRR_INV_RM_TRANSFERRED);
}

void xrr_on_actor_item_spent(u16 item_id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active() || mgr->is_host()) return;
    send_inv_item_remove(mgr, static_cast<u32>(item_id), XRR_INV_RM_CONSUMED);
}

void xrr_on_actor_item_take(CInventoryItem* item)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active()) return;

    xrr_use_gesture_on_item_take(item);

    if (mgr->is_host()) return;

    CObject* actor = Level().CurrentEntity();
    if (!actor) return;

    pcstr section = item->object().cNameSect().c_str();
    if (!section || !section[0]) return;

    // The same key as the drop: a transient item is consumed by the script that made
    // it, and a cform-less one could never be dropped back to the host.
    if (xrr_section_is_untracked(section)) return;

    // CActor::OnItemTake also runs for a peer avatar.
    CObject* parent = item->object().H_Parent();
    if (!parent || !Actor() || parent->ID() != Actor()->ID()) return;

    const u16 obj_id       = item->object().ID();
    const u32 peer_item_id = static_cast<u32>(obj_id);

    // A Lua take callback (ammo aggregation) can release the item before this
    // hook runs; its REMOVE is already on the wire, so an ADD would resurrect it.
    if (xrr_server_entity_lost(&item->object())) return;

    // Our own inventory is always ours to save, a fresh-mint copy left unsaved included.
    if (const CALifeSimulator* alife = ai().get_alife())
        if (CSE_Abstract* se = alife->objects().object(obj_id, true))
            if (CSE_ALifeObject* ao = smart_cast<CSE_ALifeObject*>(se))
                ao->m_flags.set(CSE_ALifeObject::flCanSave, TRUE);

    // No TAKE_GROUND here: a routed pickup already sent it via SendPickUpEvent.
    const XrrItemSnapshot snap = XrrItemSnapshot::from_item(item);
    const u8 slot  = static_cast<u8>(std::min(item->CurrSlot(), u16(0xFE)));
    const u8 place = static_cast<u8>(item->CurrPlace());
    send_inv_item_add(mgr, peer_item_id, snap, slot, place);
}

// Inventory-mutation bridge guards

static CInventoryItem* xrr_actor_owned_item(u16 item_id)
{
    CObject* obj = Level().Objects.net_Find(item_id);
    if (!obj) return nullptr;
    CInventoryItem* itm = smart_cast<CInventoryItem*>(obj);
    if (!itm) return nullptr;
    CObject* parent = itm->object().H_Parent();
    if (!parent || !Actor() || parent->ID() != Actor()->ID()) return nullptr;
    return itm;
}

// Vanilla writes ground items too: bind_item's first-update restore puts the
// saved condition back after peers already received the spawn from the CSE.
static CInventoryItem* xrr_host_free_standing_item(u16 item_id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host()) return nullptr;
    CObject* obj = Level().Objects.net_Find(item_id);
    CInventoryItem* itm = obj ? smart_cast<CInventoryItem*>(obj) : nullptr;
    return (itm && !itm->object().H_Parent()) ? itm : nullptr;
}

static CInventoryItem* xrr_own_item_to_voice(u16 item_id)
{
    CInventoryItem* itm = xrr_actor_owned_item(item_id);
    if (!itm) itm = xrr_host_free_standing_item(item_id);
    if (!itm) return nullptr;
    // A peer's untracked item has no host copy. On the host, ITEM_STATE's own
    // target check applies the spawn rule, so the two cannot disagree.
    XrrNetManager* mgr = XrrNetManager::get();
    if (mgr && !mgr->is_host() && xrr_section_is_untracked(itm->object().cNameSect().c_str()))
        return nullptr;
    return itm;
}

// Box or corpse only: live NPCs and avatars have their own channels.
static CInventoryItem* xrr_container_held_item(u16 item_id)
{
    CObject* obj = Level().Objects.net_Find(item_id);
    CInventoryItem* itm = obj ? smart_cast<CInventoryItem*>(obj) : nullptr;
    if (!itm) return nullptr;
    CObject* parent = itm->object().H_Parent();
    if (!parent) return nullptr;
    return xrr_container_kind(parent) != XRR_CONT_NONE ? itm : nullptr;
}

// A companion's inventory is shared: the peers' companion UI reads these items'
// se vars (the assigned-item marker among them).
static bool xrr_companion_held_item(u16 item_id)
{
    static const shared_str companion("npcx_is_companion");
    CObject* obj = Level().Objects.net_Find(item_id);
    CInventoryItem* itm = obj ? smart_cast<CInventoryItem*>(obj) : nullptr;
    CObject* parent = itm ? itm->object().H_Parent() : nullptr;
    CInventoryOwner* owner = parent ? smart_cast<CInventoryOwner*>(parent) : nullptr;
    return owner && owner->HasInfo(companion);
}

// Trader stock and a live NPC's carried loot. Slotted gear is the mirror weapon
// stream's, and an avatar's items are its owner's to report.
static bool xrr_npc_ruck_item(u16 item_id)
{
    CObject* obj = Level().Objects.net_Find(item_id);
    CInventoryItem* itm = obj ? smart_cast<CInventoryItem*>(obj) : nullptr;
    CObject* parent = itm ? itm->object().H_Parent() : nullptr;
    if (!parent || (Actor() && parent->ID() == Actor()->ID()) || xrr_is_player_dummy(parent->ID()))
        return false;
    return smart_cast<CInventoryOwner*>(parent) && xrr_container_kind(parent) == XRR_CONT_NONE
        && itm->CurrPlace() == eItemPlaceRuck;
}

// Host: every holder whose items peers show, for a discrete state write.
static bool host_voices_item(u16 item_id)
{
    return xrr_own_item_to_voice(item_id) || xrr_container_held_item(item_id)
        || xrr_companion_held_item(item_id) || xrr_npc_ruck_item(item_id);
}

// Outside the peer-chain window the peer's binder restores stale cached values
// onto box children coming online; forwarding those would undo host writes.
static u16 xrr_peer_container_mutate_parent(XrrNetManager* mgr, u16 item_id)
{
    if (!mgr->peer_chain_window()) return 0;
    CInventoryItem* itm = xrr_container_held_item(item_id);
    if (!itm) return 0;
    if (xrr_section_is_untracked(itm->object().cNameSect().c_str())) return 0;
    return itm->object().H_Parent()->ID();
}

// Engine bridge: inventory mutations

void xrr_on_actor_item_place_changed(CInventoryItem* item)
{
    if (!item) return;
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active() || mgr->is_host()) return;

    const u16 item_id = item->object().ID();
    if (!xrr_own_item_to_voice(item_id)) return;

    const u8 slot  = static_cast<u8>(std::min(item->CurrSlot(), u16(0xFE)));
    const u8 place = static_cast<u8>(item->CurrPlace());
    send_inv_item_mutate_slot_place(mgr, static_cast<u32>(item_id), slot, place);
}

void xrr_on_weapon_reload(u16 weapon_id, u16 new_ammo_elapsed, u8 ammo_type,
                          u16 box_id, u16 box_count)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active()) return;
    if (!xrr_own_item_to_voice(weapon_id)) return;

    if (mgr->is_host())
    {
        // Reads the live canonical magazines, so the GL swap below does not apply.
        xrr_broadcast_item_state(weapon_id, INV_F_AMMO_ELAPSED | INV_F_AMMO_TYPE | INV_F_GL_GRENADES);
        if (box_id != 0 && box_count > 0)
            xrr_broadcast_item_state(box_id, INV_F_COUNT);
        return;
    }

    // With a GL, PerformSwitchGL's swap makes the passed ammo values the GL
    // magazine's, so both magazines are read off the live weapon.
    if (CObject* o = Level().Objects.net_Find(weapon_id))
    {
        if (CWeaponMagazinedWGrenade* glw = smart_cast<CWeaponMagazinedWGrenade*>(o))
        {
            u16 pc; u8 pt, gc, gt;
            glw->GetCanonicalMagazines(pc, pt, gc, gt);
            send_inv_item_mutate_ammo(mgr, static_cast<u32>(weapon_id), pc, pt);
            send_inv_item_mutate_gl(mgr, static_cast<u32>(weapon_id),
                static_cast<u8>(((gt & 0x3) << 6) | (gc & 0x3F)));
            if (box_id != 0 && box_count > 0)
                send_inv_item_mutate_count(mgr, static_cast<u32>(box_id), box_count);
            return;
        }
    }

    send_inv_item_mutate_ammo(mgr, static_cast<u32>(weapon_id), new_ammo_elapsed, ammo_type);

    if (box_id != 0 && box_count > 0)
        send_inv_item_mutate_count(mgr, static_cast<u32>(box_id), box_count);
}

// Peer only: the host's own magazines persist through its save. FireEnd runs on every
// exit from fire (release, stop, hide, reload), so a burst is reported once, at its end.
static xr_vector<u16> s_fired_weapons;

void xrr_note_own_weapon_shot(u16 weapon_id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || mgr->is_host()) return;
    if (std::find(s_fired_weapons.begin(), s_fired_weapons.end(), weapon_id) == s_fired_weapons.end())
        s_fired_weapons.push_back(weapon_id);
}

void xrr_on_weapon_fire_end(u16 weapon_id)
{
    auto fired = std::find(s_fired_weapons.begin(), s_fired_weapons.end(), weapon_id);
    if (fired == s_fired_weapons.end()) return;
    s_fired_weapons.erase(fired);

    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active() || mgr->is_host()) return;
    CInventoryItem* itm = xrr_own_item_to_voice(weapon_id);
    CWeaponMagazined* wpn = itm ? smart_cast<CWeaponMagazined*>(&itm->object()) : nullptr;
    if (!wpn) return;

    u16 count = static_cast<u16>(wpn->GetAmmoElapsed());
    u8  type  = wpn->GetAmmoType();
    if (CWeaponMagazinedWGrenade* glw = smart_cast<CWeaponMagazinedWGrenade*>(wpn))
    {
        u8 gc, gt;
        glw->GetCanonicalMagazines(count, type, gc, gt);
    }
    send_inv_item_mutate_ammo(mgr, static_cast<u32>(weapon_id), count, type);
}

// Covers firing too: LaunchGrenade bypasses ReloadMagazine.
void xrr_on_gl_grenade_change(u16 weapon_id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active()) return;
    if (!xrr_own_item_to_voice(weapon_id)) return;

    if (mgr->is_host())
    {
        xrr_broadcast_item_state(weapon_id, INV_F_GL_GRENADES);
        return;
    }

    CObject* o = Level().Objects.net_Find(weapon_id);
    CWeaponMagazinedWGrenade* glw = smart_cast<CWeaponMagazinedWGrenade*>(o);
    if (!glw) return;

    u16 pc; u8 pt, gc, gt;
    glw->GetCanonicalMagazines(pc, pt, gc, gt);
    send_inv_item_mutate_gl(mgr, static_cast<u32>(weapon_id),
        static_cast<u8>(((gt & 0x3) << 6) | (gc & 0x3F)));
}

void xrr_on_weapon_addon_change(u16 weapon_id, u8 new_state)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active()) return;
    if (mgr->is_host())
    {
        if (host_voices_item(weapon_id))
            xrr_broadcast_item_state(weapon_id, INV_F_ADDON_STATE);
        return;
    }
    if (!xrr_own_item_to_voice(weapon_id)) return;
    send_inv_item_mutate_addon_state(mgr, static_cast<u32>(weapon_id), new_state);
}

void xrr_on_weapon_addon_attached(u16 weapon_id, u8 new_addon_state,
                                   u16 consumed_item_id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active()) return;
    if (mgr->is_host())
    {
        // The consumed addon's removal rides the destroy hook.
        if (host_voices_item(weapon_id))
            xrr_broadcast_item_state(weapon_id, INV_F_ADDON_STATE);
        return;
    }
    if (!xrr_own_item_to_voice(weapon_id)) return;
    send_inv_item_mutate_addon_state(mgr, static_cast<u32>(weapon_id), new_addon_state);
    send_inv_item_remove(mgr, static_cast<u32>(consumed_item_id), XRR_INV_RM_CONSUMED);
}

// Only the bitfield: the addon respawning into the owner rides the creation channels.
void xrr_on_weapon_addon_detached(u16 weapon_id, u8 new_addon_state)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active()) return;
    if (mgr->is_host())
    {
        if (host_voices_item(weapon_id))
            xrr_broadcast_item_state(weapon_id, INV_F_ADDON_STATE);
        return;
    }
    if (!xrr_own_item_to_voice(weapon_id)) return;
    send_inv_item_mutate_addon_state(mgr, static_cast<u32>(weapon_id), new_addon_state);
}

void xrr_on_item_upgrade_installed(u16 item_id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active()) return;

    if (mgr->is_host())
    {
        if (host_voices_item(item_id))
            xrr_broadcast_item_state(item_id, INV_F_UPGRADES);
        return;
    }

    CInventoryItem* itm = xrr_own_item_to_voice(item_id);
    if (!itm) return;

    const CInventoryItem::Upgrades_type& upgs = itm->upgardes();
    xr_vector<xr_string> upgrades;
    upgrades.reserve(upgs.size());
    for (const auto& upg : upgs)
        upgrades.emplace_back(upg.c_str());

    send_inv_item_mutate_upgrades(mgr, static_cast<u32>(item_id), upgrades);
}

void xrr_on_remaining_uses_changed(u16 item_id, u8 new_uses)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active()) return;

    if (mgr->is_host())
    {
        if (host_voices_item(item_id))
            xrr_broadcast_item_state(item_id, INV_F_REMAINING_USES);
        return;
    }

    if (!xrr_own_item_to_voice(item_id))
    {
        if (const u16 cont = xrr_peer_container_mutate_parent(mgr, item_id))
            xrr_send_container_mutate(cont, item_id, INV_F_REMAINING_USES);
        return;
    }
    send_inv_item_mutate_remaining_uses(mgr, static_cast<u32>(item_id), new_uses);
}

// Deferred per-item se_object resync, coalescing a frame's rewrites into one capture.
// in_window: the peer-chain window was open at the write; the defer outlives it.
struct XrrPendingPartsResync { u16 item_id; u32 ready_at_ms; bool in_window; };
static xr_vector<XrrPendingPartsResync> s_pending_parts_resync;

void xrr_enqueue_parts_resync(u16 item_id)
{
    // Solo reaches this too, and nothing drains the queue there.
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active()) return;

    const u32  ready     = Device.dwTimeGlobal + 100;   // a later frame, after set_parts_con
    const bool in_window = mgr->peer_chain_window();
    for (auto& e : s_pending_parts_resync)
        if (e.item_id == item_id)
        {
            e.ready_at_ms = ready;
            e.in_window   = e.in_window || in_window;
            return;
        }
    s_pending_parts_resync.push_back({ item_id, ready, in_window });
}

void xrr_tick_pending_parts_resync()
{
    if (s_pending_parts_resync.empty()) return;

    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active())
    {
        s_pending_parts_resync.clear();
        return;
    }

    const u32 now = Device.dwTimeGlobal;
    // Index-based and copying each entry: capturing a blob runs Lua that can
    // re-enter xrr_enqueue_parts_resync and reallocate this vector.
    size_t write = 0;
    for (size_t read = 0; read < s_pending_parts_resync.size(); ++read)
    {
        const XrrPendingPartsResync e = s_pending_parts_resync[read];
        if (now < e.ready_at_ms)
        {
            s_pending_parts_resync[write++] = e;
            continue;
        }
        const u16 id = e.item_id;
        if (mgr->is_host())
        {
            if (host_voices_item(id) || xrr_item_rides_world_channel(xrr_server_entity(id)))
                xrr_broadcast_item_state(id, INV_F_SE_DATA);
        }
        else if (xrr_actor_owned_item(id))
        {
            send_inv_item_mutate_se(mgr, static_cast<u32>(id),
                                        xrr_capture_item_se_blob(id));
        }
        else if (e.in_window)
        {
            if (CInventoryItem* itm = xrr_container_held_item(id))
                xrr_send_container_mutate(itm->object().H_Parent()->ID(), id, INV_F_SE_DATA);
        }
    }
    s_pending_parts_resync.erase(s_pending_parts_resync.begin() + write,
                                 s_pending_parts_resync.end());
}

struct SentCondition { shared_str section; float value; };
static std::unordered_map<u16, SentCondition> s_item_condition_sent;

void xrr_item_sent_caps_clear()
{
    s_item_condition_sent.clear();
    s_fired_weapons.clear();
    s_pending_parts_resync.clear();
}

void xrr_on_item_condition_set(u16 item_id, float new_condition, bool discrete)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active()) return;

    const bool own = xrr_own_item_to_voice(item_id) != nullptr;
    u16 cont = 0;
    if (!own)
    {
        if (mgr->is_host())
        {
            // Per-shot wear on a companion's or NPC's gun stays theirs to simulate.
            if (!xrr_container_held_item(item_id) && !(discrete && host_voices_item(item_id)))
                return;
        }
        else
        {
            cont = xrr_peer_container_mutate_parent(mgr, item_id);
            if (!cont) return;
        }
    }

    const float CONDITION_DELTA_THRESHOLD = 0.01f;

    // Section-fingerprinted: a restock recycles ids, and a new item's first value must go out.
    CObject* obj = Level().Objects.net_Find(item_id);
    const shared_str section = obj ? obj->cNameSect() : shared_str();
    auto it = s_item_condition_sent.find(item_id);
    if (it != s_item_condition_sent.end() && it->second.section == section)
    {
        float delta = new_condition - it->second.value;
        if (delta < 0.f) delta = -delta;
        if (delta < CONDITION_DELTA_THRESHOLD) return;
    }
    s_item_condition_sent[item_id] = { section, new_condition };

    if (mgr->is_host())
        xrr_broadcast_item_state(item_id, INV_F_CONDITION);
    else if (own)
        send_inv_item_mutate_condition(mgr, static_cast<u32>(item_id), new_condition);
    else
        xrr_send_container_mutate(cont, item_id, INV_F_CONDITION);
}

// Not the host's own items: player state rides the player channel, and reload
// scripts write it once per round.
void xrr_on_item_ammo_set(u16 item_id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host() || !mgr->is_session_active()) return;

    CObject* obj = Level().Objects.net_Find(item_id);
    if (!obj) return;
    const bool voiced = obj->H_Parent()
        ? xrr_container_held_item(item_id) || xrr_npc_ruck_item(item_id)
        : xrr_item_rides_world_channel(xrr_server_entity(item_id));
    if (!voiced) return;
    const u16 mask = smart_cast<CWeaponAmmo*>(obj) ? u16(INV_F_COUNT)
                                                   : u16(INV_F_AMMO_ELAPSED | INV_F_AMMO_TYPE);
    xrr_broadcast_item_state(item_id, mask);
}

void xrr_on_alife_actor_item_release(u16 item_id, u16 parent_id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active()) return;

    if (mgr->is_host())
    {
        xrr_on_host_alife_item_release(item_id, parent_id);
        return;
    }
    // Actor() asserts on a NULL Level().game during CALifeStorageManager::load,
    // whose stale-entity purges already reach this hook.
    extern CActor* g_actor;
    if (!g_actor || !ai().get_alife()) return;

    const u16 actor_id = g_actor->ID();
    if (parent_id == u16(-1)) return;
    if (item_id   == actor_id) return;

    // Attached scopes and nested containers resolve to the actor through their carrier.
    u16 cur = parent_id;
    for (int hops = 0; hops < 8 && cur != u16(-1); ++hops)
    {
        if (cur == actor_id)
        {
            send_inv_item_remove(mgr, static_cast<u32>(item_id), XRR_INV_RM_DEPLETED);
            // Capped: an ammo aggregation pass releases boxes in bursts.
            static u32 s_release_lines = 0;
            if (s_release_lines < 40)
            {
                ++s_release_lines;
                CSE_Abstract* se = ai().alife().objects().object(item_id, true);
                Msg("[xrRazom][diag] InvRemove sent: id=%u sec=%s parent=%u (hops=%d)",
                    item_id, se ? se->s_name.c_str() : "<gone>", parent_id, hops);
            }
            return;
        }
        CSE_Abstract* p = ai().alife().objects().object(cur, true);
        if (!p) return;
        cur = p->ID_Parent;
    }
}

void xrr_item_intent_give(XrrNetManager* mgr, u64 target_netid, u16 item_id)
{
    if (!mgr->is_session_active())            return;
    if (!g_pGameLevel)                       return;

    CObject* obj = Level().Objects.net_Find(item_id);
    if (!obj)
    {
        Msg("![xrRazom][send-to] item %u not found locally", item_id);
        return;
    }
    CInventoryItem* item = smart_cast<CInventoryItem*>(obj);
    if (!item)
    {
        Msg("![xrRazom][send-to] obj %u is not a CInventoryItem", item_id);
        return;
    }

    // The UI can race a move out of the actor's inventory.
    CObject* actor_obj = Level().CurrentEntity();
    if (!actor_obj) return;
    if (obj->H_Parent() != actor_obj)
    {
        Msg("![xrRazom][send-to] item %u parent is not the local actor", item_id);
        return;
    }

    const XrrItemSnapshot snap = XrrItemSnapshot::from_item(item);
    if (snap.section.empty()) return;

    // Built before the host-as-giver transfer below moves the entity.
    const u64 sender_netid = mgr->is_host() ? u64(0) : mgr->get_my_snetid();

    XrrWriter w;
    w.w_u8(XRR_INTENT_GIVE);
    w.w_u64(sender_netid);
    w.w_u64(target_netid);
    w.w_str(mgr->get_nickname());
    snap.write(w);

    if (mgr->is_host())
    {
        if (target_netid == 0 || target_netid == mgr->get_my_snetid())
        {
            Msg("![xrRazom][send-to] host send-to-self ignored");
            return;
        }

        // Only a completed transfer completes the gift, as on the peer-giver path.
        // The ownership seam sends ITEM_MOVE ahead of GIVE on the same lane.
        const u16 avatar_h = mgr->dummies().avatar_id(target_netid);
        if (avatar_h == u16(-1) || !xrr_transfer_item(item_id, avatar_h, nullptr, &snap))
        {
            Msg("![xrRazom][send-to] gift %s(%u) -> avatar of %llu could not be transferred "
                "— refused, kept", snap.section.c_str(), item_id, target_netid);
            return;
        }
        mgr->send_rpc_to(target_netid, XrrMsgType::ITEM_INTENT, w.buf);
    }
    else
    {
        xrr_mark_send_to_peer_transfer(item_id);
        mgr->send_to_host_reliable(XrrMsgType::ITEM_INTENT, w.buf);
    }

    Msg("[xrRazom][send-to] sent target=%llu sec=%s item=%u",
        target_netid, snap.section.c_str(), item_id);
}

// The snapshot's item_id stays 0xFFFF, so the recipient spawns a fresh copy.
void xrr_item_intent_gift_section(XrrNetManager* mgr, u64 target_netid, pcstr section, float condition)
{
    if (!mgr->is_host())                     return;
    if (!mgr->is_session_active())            return;
    if (!section || !*section)               return;
    if (target_netid == 0 || target_netid == mgr->get_my_snetid())
    {
        Msg("![xrRazom][use] gift-section %s: host cannot target itself", section);
        return;
    }

    XrrItemSnapshot snap;
    snap.section   = section;
    snap.condition = condition;

    XrrWriter w;
    w.w_u8(XRR_INTENT_GIVE);
    w.w_u64(0);              // host-as-sender sentinel
    w.w_u64(target_netid);
    w.w_str("");             // empty nick = quiet grant
    snap.write(w);
    mgr->send_rpc_to(target_netid, XrrMsgType::ITEM_INTENT, w.buf);
    Msg("[xrRazom][use] gift-section %s cond=%.2f -> %llu", section, condition, target_netid);
}

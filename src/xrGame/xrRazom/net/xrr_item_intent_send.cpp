#include "stdafx.h"
#include "pch_script.h"
#include "xrr_net_manager.h"
#include "xrr_item_intent_send.h"
#include "xrr_send.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_engine_bridge.h"
#include "../core/xrr_lifetime.h"
#include "../core/xrr_item_wire.h"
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

static bool send_item_drop(XrrPeer& peer, const XrrItemSnapshot& snap, float x, float y,
                           float z, u32 lvid, u16 gvid, u32 shared_id)
{
    XrrWriter writer;
    writer.w_u8(XRR_INTENT_DROP);
    writer.w_f32(x); writer.w_f32(y); writer.w_f32(z);
    writer.w_u32(lvid);
    writer.w_u16(gvid);
    writer.w_u32(shared_id);
    // Variable length, so last.
    snap.write(writer);
    return xrr_send(peer, XrrMsgType::ITEM_INTENT, writer.buf);
}

static bool send_actor_drop(XrrPeer& peer, CObject* actor, CInventoryItem* item)
{
    const Fvector& pos = actor->Position();
    CGameObject* go = smart_cast<CGameObject*>(actor);
    const u32 lvid = go ? go->ai_location().level_vertex_id() : 0;
    const u16 gvid = go ? go->ai_location().game_vertex_id() : 0;
    return send_item_drop(peer, XrrItemSnapshot::from_item(item), pos.x, pos.y, pos.z,
                          lvid, gvid, static_cast<u32>(item->object().ID()));
}

void xrr_tick_intent_drops(XrrPeer& peer)
{
    const xr_vector<u16> queued = xrr_intent_queued_drops();
    if (queued.empty()) return;
    CObject* actor = Level().CurrentEntity();
    for (const u16 item_id : queued)
    {
        // xrr_live_object also refuses an id whose object and server entity disagree on section.
        CObject* obj = xrr_live_object(item_id);
        CInventoryItem* item = obj ? smart_cast<CInventoryItem*>(obj) : nullptr;
        const CSE_Abstract* se = xrr_server_entity(item_id);
        if (!actor || !item || !se || se->ID_Parent != actor->ID() || obj->H_Parent() != actor)
        {
            xrr_intent_clear_inflight(item_id);
            Msg("[xrRazom][route] DROP of %u dropped before sending: the actor no longer holds it",
                item_id);
            continue;
        }
        if (!send_actor_drop(peer, actor, item))
        {
            xrr_intent_clear_inflight(item_id);
            Msg("![xrRazom][route] DROP of %s(%u) not sent: the send failed — the item stays held",
                obj->cNameSect().c_str(), item_id);
            continue;
        }
        xrr_intent_mark_drop_sent(item_id);
        Msg("[xrRazom][route] DROP sent: %s(%u)", obj->cNameSect().c_str(), item_id);
    }
}

void xrr_item_intent_pickup(XrrPeer& peer, pcstr section, float x, float y, float z,
                            u32 shared_id)
{
    XrrWriter writer;
    writer.w_u8(XRR_INTENT_TAKE_GROUND);
    writer.w_str(section);
    writer.w_f32(x); writer.w_f32(y); writer.w_f32(z);
    writer.w_u32(shared_id);
    xrr_send(peer, XrrMsgType::ITEM_INTENT, writer.buf);
}

// Delta-inventory senders, peer -> host

// Field payloads that follow must be written in ascending mask-bit order.
static void begin_inv_mutate(XrrWriter& writer, u32 peer_item_id, u16 mask)
{
    writer.w_u8(XRR_INTENT_MUTATE);
    writer.w_u32(peer_item_id);
    writer.w_u16(mask);
}

static void send_inv_item_add(XrrPeer& peer, u32 peer_item_id, const XrrItemSnapshot& snap,
                              u8 slot, u8 place)
{
    XrrWriter writer;
    writer.w_u8(XRR_INTENT_ADD);
    writer.w_u32(peer_item_id);
    snap.write(writer);
    writer.w_u8(slot);
    writer.w_u8(place);
    xrr_send(peer, XrrMsgType::ITEM_INTENT, writer.buf);
}

static void send_inv_item_remove(XrrPeer& peer, u32 peer_item_id, u8 reason)
{
    XrrWriter writer;
    writer.w_u8(XRR_INTENT_REMOVE);
    writer.w_u32(peer_item_id);
    writer.w_u8(reason);             // XrrInvRemoveReason
    xrr_send(peer, XrrMsgType::ITEM_INTENT, writer.buf);
}

static void send_inv_item_mutate_condition(XrrPeer& peer, u32 peer_item_id, float condition)
{
    XrrWriter writer;
    begin_inv_mutate(writer, peer_item_id, INV_F_CONDITION);
    writer.w_f32(condition);
    xrr_send(peer, XrrMsgType::ITEM_INTENT, writer.buf);
}

static void send_inv_item_mutate_count(XrrPeer& peer, u32 peer_item_id, u16 count)
{
    XrrWriter writer;
    begin_inv_mutate(writer, peer_item_id, INV_F_COUNT);
    writer.w_u16(count);
    xrr_send(peer, XrrMsgType::ITEM_INTENT, writer.buf);
}

static void send_inv_item_mutate_ammo(XrrPeer& peer, u32 peer_item_id, u16 ammo_elapsed, u8 ammo_type)
{
    XrrWriter writer;
    begin_inv_mutate(writer, peer_item_id, INV_F_AMMO_ELAPSED | INV_F_AMMO_TYPE);
    writer.w_u16(ammo_elapsed);
    writer.w_u8(ammo_type);
    xrr_send(peer, XrrMsgType::ITEM_INTENT, writer.buf);
}

static void send_inv_item_mutate_gl(XrrPeer& peer, u32 peer_item_id, u8 gl_grenades)
{
    XrrWriter writer;
    begin_inv_mutate(writer, peer_item_id, INV_F_GL_GRENADES);
    writer.w_u8(gl_grenades);        // underbarrel GL packed byte (type<<6 | count)
    xrr_send(peer, XrrMsgType::ITEM_INTENT, writer.buf);
}

static void send_inv_item_mutate_addon_state(XrrPeer& peer, u32 peer_item_id, u8 addon_state)
{
    XrrWriter writer;
    begin_inv_mutate(writer, peer_item_id, INV_F_ADDON_STATE);
    writer.w_u8(addon_state);
    // The bitfield says "a scope"; the index and section say which one.
    CObject* obj = Level().Objects.net_Find(static_cast<u16>(peer_item_id));
    CWeapon* wpn = smart_cast<CWeapon*>(obj);
    xrr_write_scope(writer, wpn ? wpn->m_cur_scope : u8(0), wpn ? xrr_scope_section(wpn) : xr_string());
    xrr_send(peer, XrrMsgType::ITEM_INTENT, writer.buf);
}

static void send_inv_item_mutate_slot_place(XrrPeer& peer, u32 peer_item_id, u8 slot, u8 place)
{
    XrrWriter writer;
    begin_inv_mutate(writer, peer_item_id, INV_F_SLOT | INV_F_PLACE);
    writer.w_u8(slot);
    writer.w_u8(place);
    xrr_send(peer, XrrMsgType::ITEM_INTENT, writer.buf);
}

static void send_inv_item_mutate_remaining_uses(XrrPeer& peer, u32 peer_item_id, u8 remaining_uses)
{
    XrrWriter writer;
    begin_inv_mutate(writer, peer_item_id, INV_F_REMAINING_USES);
    writer.w_u8(remaining_uses);
    xrr_send(peer, XrrMsgType::ITEM_INTENT, writer.buf);
}

static void send_inv_item_mutate_upgrades(XrrPeer& peer, u32 peer_item_id,
                                          const xr_vector<xr_string>& upgrades)
{
    XrrWriter writer;
    begin_inv_mutate(writer, peer_item_id, INV_F_UPGRADES);
    const u8 count = upgrades.size() < 255 ? static_cast<u8>(upgrades.size()) : u8(255);
    writer.w_u8(count);
    for (u8 i = 0; i < count; ++i)
        writer.w_str(upgrades[i].c_str());
    xrr_send(peer, XrrMsgType::ITEM_INTENT, writer.buf);
}

static void send_inv_item_mutate_se(XrrPeer& peer, u32 peer_item_id, const xr_vector<u8>& se_blob)
{
    XrrWriter writer;
    begin_inv_mutate(writer, peer_item_id, INV_F_SE_DATA);
    xrr_write_se_blob_field(writer, se_blob);
    xrr_send(peer, XrrMsgType::ITEM_INTENT, writer.buf);
}

// Engine bridge: item drop / pickup

void xrr_on_actor_item_drop(CInventoryItem* item)
{
    // Every machine throws its own copy; streamed from the throw on, each settles
    // where the host's does. CInventory::DropItem activates the shell right after.
    if (XrrHost* host = xrr_host())
    {
        host->net.phys_broadcast().mark_interesting(item->object().ID(), /*loose_item=*/true);
        return;
    }

    XrrPeer* peer = xrr_peer();
    if (!peer) return;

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
            send_inv_item_remove(*peer, peer_item_id, XRR_INV_RM_CONSUMED);
            return;
        }
    }

    if (CWeaponAmmo* ammo = smart_cast<CWeaponAmmo*>(&item->object()))
    {
        if (ammo->m_boxCurr == 0)
        {
            send_inv_item_remove(*peer, peer_item_id, XRR_INV_RM_DEPLETED);
            return;
        }
    }

    // A drop callback released the item before this hook ran (vanilla money on take),
    // even inside a transfer window. The drop's reject had already cleared its parent,
    // so the release hook sent no REMOVE.
    if (xrr_server_entity_lost(&item->object()))
    {
        send_inv_item_remove(*peer, peer_item_id, XRR_INV_RM_DEPLETED);
        return;
    }

    // A put or a sell: the intent moves the host's copy, and a refusal restates it to us,
    // so a REMOVE here would destroy a refused item. Grounded instead, a script dropped
    // the item right after a take marked it, and the avatar's copy goes.
    if (xrr_is_trade_transfer(obj_id) || xrr_is_container_transfer(obj_id))
    {
        if (xrr_server_entity(obj_id)->ID_Parent == u16(-1))
            send_inv_item_remove(*peer, peer_item_id, XRR_INV_RM_TRANSFERRED);
        return;
    }

    if (xrr_is_send_to_peer_transfer(obj_id))
    {
        send_inv_item_remove(*peer, peer_item_id, XRR_INV_RM_TRANSFERRED);
        return;
    }

    if (xrr_verb_is_moving_own_item(obj_id))
    {
        send_inv_item_remove(*peer, peer_item_id, XRR_INV_RM_TRANSFERRED);
        return;
    }

    // A reject xrr_route_actor_item_drop lets through yet the engine grounds (an
    // artefact's activation) is still applied first. The REMOVE follows the DROP on
    // the same reliable lane, so the host has already grounded the entity.
    send_actor_drop(*peer, actor, item);
    send_inv_item_remove(*peer, peer_item_id, XRR_INV_RM_TRANSFERRED);
}

void xrr_on_actor_item_spent(u16 item_id)
{
    XrrPeer* peer = xrr_peer();
    if (!peer) return;
    send_inv_item_remove(*peer, static_cast<u32>(item_id), XRR_INV_RM_CONSUMED);
}

void xrr_on_actor_item_take(CInventoryItem* item)
{
    if (xrr_host())
    {
        xrr_use_gesture_on_item_take(item);
        return;
    }
    XrrPeer* peer = xrr_peer();
    if (!peer) return;

    xrr_use_gesture_on_item_take(item);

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
    send_inv_item_add(*peer, peer_item_id, snap, slot, place);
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
static CInventoryItem* host_free_standing_item(XrrHost&, u16 item_id)
{
    CObject* obj = Level().Objects.net_Find(item_id);
    CInventoryItem* itm = obj ? smart_cast<CInventoryItem*>(obj) : nullptr;
    return (itm && !itm->object().H_Parent()) ? itm : nullptr;
}

static CInventoryItem* host_own_item_to_voice(XrrHost& host, u16 item_id)
{
    CInventoryItem* itm = xrr_actor_owned_item(item_id);
    return itm ? itm : host_free_standing_item(host, item_id);
}

// An untracked item has no host copy. On the host, ITEM_STATE's own target
// check applies the spawn rule, so the two cannot disagree.
static CInventoryItem* peer_own_item_to_voice(XrrPeer&, u16 item_id)
{
    CInventoryItem* itm = xrr_actor_owned_item(item_id);
    if (!itm) return nullptr;
    if (xrr_section_is_untracked(itm->object().cNameSect().c_str())) return nullptr;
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

// Any place in a live NPC's inventory. An avatar's items are its owner's to report.
static CInventoryItem* xrr_npc_held_item(u16 item_id)
{
    CObject* obj = Level().Objects.net_Find(item_id);
    CInventoryItem* itm = obj ? smart_cast<CInventoryItem*>(obj) : nullptr;
    CObject* parent = itm ? itm->object().H_Parent() : nullptr;
    if (!parent || (Actor() && parent->ID() == Actor()->ID()) || xrr_is_player_dummy(parent->ID()))
        return nullptr;
    return smart_cast<CInventoryOwner*>(parent) && xrr_container_kind(parent) == XRR_CONT_NONE
        ? itm : nullptr;
}

// Trader stock and a live NPC's carried loot. Slotted gear's ammo, addons and
// condition are the mirror weapon stream's.
static bool xrr_npc_ruck_item(u16 item_id)
{
    const CInventoryItem* itm = xrr_npc_held_item(item_id);
    return itm && itm->CurrPlace() == eItemPlaceRuck;
}

// Every holder whose items peers show, for a discrete state write.
static bool host_voices_item(XrrHost& host, u16 item_id)
{
    return host_own_item_to_voice(host, item_id) || xrr_container_held_item(item_id)
        || xrr_companion_held_item(item_id) || xrr_npc_ruck_item(item_id);
}

// Outside the peer-chain window the peer's binder restores stale cached values
// onto box children coming online; forwarding those would undo host writes.
static u16 peer_container_mutate_parent(XrrPeer& peer, u16 item_id)
{
    if (!peer.net.peer_chain_window()) return 0;
    CInventoryItem* itm = xrr_container_held_item(item_id);
    if (!itm) return 0;
    if (xrr_section_is_untracked(itm->object().cNameSect().c_str())) return 0;
    return itm->object().H_Parent()->ID();
}

// Engine bridge: inventory mutations

void xrr_on_actor_item_place_changed(CInventoryItem* item)
{
    if (!item) return;
    XrrPeer* peer = xrr_peer();
    if (!peer) return;

    const u16 item_id = item->object().ID();
    if (!peer_own_item_to_voice(*peer, item_id)) return;

    const u8 slot  = static_cast<u8>(std::min(item->CurrSlot(), u16(0xFE)));
    const u8 place = static_cast<u8>(item->CurrPlace());
    send_inv_item_mutate_slot_place(*peer, static_cast<u32>(item_id), slot, place);
}

static void host_on_weapon_reload(XrrHost& host, u16 weapon_id, u16 box_id, u16 box_count)
{
    if (!host_own_item_to_voice(host, weapon_id)) return;
    // Reads the live canonical magazines, so PerformSwitchGL's swap of the passed
    // ammo values does not apply.
    xrr_broadcast_item_state(weapon_id, INV_F_AMMO_ELAPSED | INV_F_AMMO_TYPE | INV_F_GL_GRENADES);
    if (box_id != 0 && box_count > 0)
        xrr_broadcast_item_state(box_id, INV_F_COUNT);
}

static void peer_on_weapon_reload(XrrPeer& peer, u16 weapon_id, u16 new_ammo_elapsed, u8 ammo_type,
                                  u16 box_id, u16 box_count)
{
    if (!peer_own_item_to_voice(peer, weapon_id)) return;

    // With a GL, PerformSwitchGL's swap makes the passed ammo values the GL
    // magazine's, so both magazines are read off the live weapon.
    if (CObject* obj = Level().Objects.net_Find(weapon_id))
    {
        if (CWeaponMagazinedWGrenade* glw = smart_cast<CWeaponMagazinedWGrenade*>(obj))
        {
            u16 pc; u8 pt, gc, gt;
            glw->GetCanonicalMagazines(pc, pt, gc, gt);
            send_inv_item_mutate_ammo(peer, static_cast<u32>(weapon_id), pc, pt);
            send_inv_item_mutate_gl(peer, static_cast<u32>(weapon_id),
                static_cast<u8>(((gt & 0x3) << 6) | (gc & 0x3F)));
            if (box_id != 0 && box_count > 0)
                send_inv_item_mutate_count(peer, static_cast<u32>(box_id), box_count);
            return;
        }
    }

    send_inv_item_mutate_ammo(peer, static_cast<u32>(weapon_id), new_ammo_elapsed, ammo_type);

    if (box_id != 0 && box_count > 0)
        send_inv_item_mutate_count(peer, static_cast<u32>(box_id), box_count);
}

void xrr_on_weapon_reload(u16 weapon_id, u16 new_ammo_elapsed, u8 ammo_type,
                          u16 box_id, u16 box_count)
{
    if (XrrHost* host = xrr_host())
        host_on_weapon_reload(*host, weapon_id, box_id, box_count);
    else if (XrrPeer* peer = xrr_peer())
        peer_on_weapon_reload(*peer, weapon_id, new_ammo_elapsed, ammo_type, box_id, box_count);
}

// Deferred per-item se_object resync, coalescing a frame's rewrites into one capture.
// in_window: the peer-chain window was open at the write; the defer outlives it.
struct XrrPendingPartsResync { u16 item_id; u32 ready_at_ms; bool in_window; };

struct SentCondition { shared_str section; float value; };

// Item ids are session-scoped.
struct ItemSendSessionState
{
    // Peer only: the host's own magazines persist through its save. FireEnd runs on every
    // exit from fire (release, stop, hide, reload), so a burst is reported once, at its end.
    xr_vector<u16> fired_weapons;
    xr_vector<XrrPendingPartsResync> pending_parts_resync;
    std::unordered_map<u16, SentCondition> condition_sent;
};
static XrrPerSession<ItemSendSessionState> s_session;

void xrr_note_own_weapon_shot(u16 weapon_id)
{
    if (!xrr_peer()) return;
    xr_vector<u16>& fired_weapons = s_session->fired_weapons;
    if (std::find(fired_weapons.begin(), fired_weapons.end(), weapon_id) == fired_weapons.end())
        fired_weapons.push_back(weapon_id);
}

void xrr_on_weapon_fire_end(u16 weapon_id)
{
    xr_vector<u16>& fired_weapons = s_session->fired_weapons;
    auto fired = std::find(fired_weapons.begin(), fired_weapons.end(), weapon_id);
    if (fired == fired_weapons.end()) return;
    fired_weapons.erase(fired);

    XrrPeer* peer = xrr_peer();
    if (!peer) return;
    CInventoryItem* itm = peer_own_item_to_voice(*peer, weapon_id);
    CWeaponMagazined* wpn = itm ? smart_cast<CWeaponMagazined*>(&itm->object()) : nullptr;
    if (!wpn) return;

    u16 count = static_cast<u16>(wpn->GetAmmoElapsed());
    u8  type  = wpn->GetAmmoType();
    if (CWeaponMagazinedWGrenade* glw = smart_cast<CWeaponMagazinedWGrenade*>(wpn))
    {
        u8 gc, gt;
        glw->GetCanonicalMagazines(count, type, gc, gt);
    }
    send_inv_item_mutate_ammo(*peer, static_cast<u32>(weapon_id), count, type);
}

static void host_on_gl_grenade_change(XrrHost& host, u16 weapon_id)
{
    if (!host_own_item_to_voice(host, weapon_id)) return;
    xrr_broadcast_item_state(weapon_id, INV_F_GL_GRENADES);
}

static void peer_on_gl_grenade_change(XrrPeer& peer, u16 weapon_id)
{
    if (!peer_own_item_to_voice(peer, weapon_id)) return;

    CObject* obj = Level().Objects.net_Find(weapon_id);
    CWeaponMagazinedWGrenade* glw = smart_cast<CWeaponMagazinedWGrenade*>(obj);
    if (!glw) return;

    u16 pc; u8 pt, gc, gt;
    glw->GetCanonicalMagazines(pc, pt, gc, gt);
    send_inv_item_mutate_gl(peer, static_cast<u32>(weapon_id),
        static_cast<u8>(((gt & 0x3) << 6) | (gc & 0x3F)));
}

// Covers firing too: LaunchGrenade bypasses ReloadMagazine.
void xrr_on_gl_grenade_change(u16 weapon_id)
{
    if (XrrHost* host = xrr_host())
        host_on_gl_grenade_change(*host, weapon_id);
    else if (XrrPeer* peer = xrr_peer())
        peer_on_gl_grenade_change(*peer, weapon_id);
}

// On an attach, the consumed addon's removal rides the destroy hook.
static void host_on_addon_state(XrrHost& host, u16 weapon_id)
{
    if (host_voices_item(host, weapon_id))
        xrr_broadcast_item_state(weapon_id, INV_F_ADDON_STATE);
}

static void peer_on_addon_state(XrrPeer& peer, u16 weapon_id, u8 new_state)
{
    if (!peer_own_item_to_voice(peer, weapon_id)) return;
    send_inv_item_mutate_addon_state(peer, static_cast<u32>(weapon_id), new_state);
}

static void peer_on_addon_attached(XrrPeer& peer, u16 weapon_id, u8 new_addon_state,
                                   u16 consumed_item_id)
{
    if (!peer_own_item_to_voice(peer, weapon_id)) return;
    send_inv_item_mutate_addon_state(peer, static_cast<u32>(weapon_id), new_addon_state);
    send_inv_item_remove(peer, static_cast<u32>(consumed_item_id), XRR_INV_RM_CONSUMED);
}

void xrr_on_weapon_addon_change(u16 weapon_id, u8 new_state)
{
    if (XrrHost* host = xrr_host())
        host_on_addon_state(*host, weapon_id);
    else if (XrrPeer* peer = xrr_peer())
        peer_on_addon_state(*peer, weapon_id, new_state);
}

void xrr_on_weapon_addon_attached(u16 weapon_id, u8 new_addon_state,
                                   u16 consumed_item_id)
{
    if (XrrHost* host = xrr_host())
        host_on_addon_state(*host, weapon_id);
    else if (XrrPeer* peer = xrr_peer())
        peer_on_addon_attached(*peer, weapon_id, new_addon_state, consumed_item_id);
}

// Only the bitfield: the addon respawning into the owner rides the creation channels.
void xrr_on_weapon_addon_detached(u16 weapon_id, u8 new_addon_state)
{
    if (XrrHost* host = xrr_host())
        host_on_addon_state(*host, weapon_id);
    else if (XrrPeer* peer = xrr_peer())
        peer_on_addon_state(*peer, weapon_id, new_addon_state);
}

static void host_on_item_upgrade(XrrHost& host, u16 item_id)
{
    if (host_voices_item(host, item_id))
        xrr_broadcast_item_state(item_id, INV_F_UPGRADES);
}

static void peer_on_item_upgrade(XrrPeer& peer, u16 item_id)
{
    CInventoryItem* itm = peer_own_item_to_voice(peer, item_id);
    if (!itm) return;

    const CInventoryItem::Upgrades_type& upgs = itm->upgardes();
    xr_vector<xr_string> upgrades;
    upgrades.reserve(upgs.size());
    for (const auto& upg : upgs)
        upgrades.emplace_back(upg.c_str());

    send_inv_item_mutate_upgrades(peer, static_cast<u32>(item_id), upgrades);
}

void xrr_on_item_upgrade_installed(u16 item_id)
{
    if (XrrHost* host = xrr_host())
        host_on_item_upgrade(*host, item_id);
    else if (XrrPeer* peer = xrr_peer())
        peer_on_item_upgrade(*peer, item_id);
}

// The whole record, like the upgrade list. Another machine's record is applied
// through apply_to, which also lands here: on the host it is an avatar's item
// (not voiced, the MUTATE forward carries it), on a peer an item it does not own.
void xrr_on_item_instance_record_changed(u16 item_id)
{
    if (XrrHost* host = xrr_host())
    {
        if (host_voices_item(*host, item_id))
            xrr_broadcast_item_state(item_id, INV_F_INSTANCE);
    }
    else if (XrrPeer* peer = xrr_peer())
    {
        CInventoryItem* itm = peer_own_item_to_voice(*peer, item_id);
        if (!itm)
        {
            if (const u16 cont = peer_container_mutate_parent(*peer, item_id))
                xrr_send_container_mutate(cont, item_id, INV_F_INSTANCE);
            return;
        }
        XrrWriter writer;
        begin_inv_mutate(writer, static_cast<u32>(item_id), INV_F_INSTANCE);
        xrr_write_se_blob_field(writer, xrr_instance_record_bytes(itm->instance_record()));
        xrr_send(*peer, XrrMsgType::ITEM_INTENT, writer.buf);
    }
}

static void host_on_remaining_uses(XrrHost& host, u16 item_id)
{
    if (host_voices_item(host, item_id))
        xrr_broadcast_item_state(item_id, INV_F_REMAINING_USES);
}

static void peer_on_remaining_uses(XrrPeer& peer, u16 item_id, u8 new_uses)
{
    if (!peer_own_item_to_voice(peer, item_id))
    {
        if (const u16 cont = peer_container_mutate_parent(peer, item_id))
            xrr_send_container_mutate(cont, item_id, INV_F_REMAINING_USES);
        return;
    }
    send_inv_item_mutate_remaining_uses(peer, static_cast<u32>(item_id), new_uses);
}

void xrr_on_remaining_uses_changed(u16 item_id, u8 new_uses)
{
    if (XrrHost* host = xrr_host())
        host_on_remaining_uses(*host, item_id);
    else if (XrrPeer* peer = xrr_peer())
        peer_on_remaining_uses(*peer, item_id, new_uses);
}

void xrr_enqueue_parts_resync(u16 item_id)
{
    // Solo reaches this too, and nothing drains the queue there.
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active()) return;

    const u32  ready     = Device.dwTimeGlobal + 100;   // a later frame, after set_parts_con
    const bool in_window = mgr->peer_chain_window();
    xr_vector<XrrPendingPartsResync>& pending = s_session->pending_parts_resync;
    for (auto& entry : pending)
        if (entry.item_id == item_id)
        {
            entry.ready_at_ms = ready;
            entry.in_window   = entry.in_window || in_window;
            return;
        }
    pending.push_back({ item_id, ready, in_window });
}

// Unlike the other host writes, se data covers an NPC's slotted gear too: the mirror
// stream carries none of it, and a peer applies SE_DATA alone without touching the rest.
static void host_resync_parts(XrrHost& host, u16 id)
{
    if (host_voices_item(host, id) || xrr_npc_held_item(id)
        || xrr_item_rides_world_channel(xrr_server_entity(id)))
        xrr_broadcast_item_state(id, INV_F_SE_DATA);
}

static void peer_resync_parts(XrrPeer& peer, const XrrPendingPartsResync& entry)
{
    const u16 id = entry.item_id;
    if (xrr_actor_owned_item(id))
    {
        send_inv_item_mutate_se(peer, static_cast<u32>(id),
                                    xrr_capture_item_se_blob(id));
    }
    else if (entry.in_window)
    {
        if (CInventoryItem* itm = xrr_container_held_item(id))
            xrr_send_container_mutate(itm->object().H_Parent()->ID(), id, INV_F_SE_DATA);
    }
}

template <class Resync>
static void drain_ready_parts_resync(Resync&& resync)
{
    const u32 now = Device.dwTimeGlobal;
    // Index-based and copying each entry: capturing a blob runs Lua that can
    // re-enter xrr_enqueue_parts_resync and reallocate this vector.
    xr_vector<XrrPendingPartsResync>& pending = s_session->pending_parts_resync;
    size_t write = 0;
    for (size_t read = 0; read < pending.size(); ++read)
    {
        const XrrPendingPartsResync entry = pending[read];
        if (now < entry.ready_at_ms)
        {
            pending[write++] = entry;
            continue;
        }
        resync(entry);
    }
    pending.erase(pending.begin() + write, pending.end());
}

void xrr_parts_resync_host_tick(XrrHost& host)
{
    if (s_session->pending_parts_resync.empty()) return;
    drain_ready_parts_resync([&host](const XrrPendingPartsResync& entry)
                             { host_resync_parts(host, entry.item_id); });
}

void xrr_flush_parts_resync(u16 item_id)
{
    XrrHost* host = xrr_host();
    if (!host) return;
    xr_vector<XrrPendingPartsResync>& pending = s_session->pending_parts_resync;
    const auto entry = std::find_if(pending.begin(), pending.end(),
                                    [item_id](const XrrPendingPartsResync& queued) { return queued.item_id == item_id; });
    if (entry == pending.end()) return;
    pending.erase(entry);
    host_resync_parts(*host, item_id);
}

void xrr_parts_resync_peer_tick(XrrPeer& peer)
{
    if (s_session->pending_parts_resync.empty()) return;
    drain_ready_parts_resync([&peer](const XrrPendingPartsResync& entry)
                             { peer_resync_parts(peer, entry); });
}

// Records the value when it reports true, so call it only for an item about to be sent.
static bool condition_changed_enough(u16 item_id, float new_condition)
{
    const float CONDITION_DELTA_THRESHOLD = 0.01f;

    // Section-fingerprinted: a restock recycles ids, and a new item's first value must go out.
    CObject* obj = Level().Objects.net_Find(item_id);
    const shared_str section = obj ? obj->cNameSect() : shared_str();
    std::unordered_map<u16, SentCondition>& condition_sent = s_session->condition_sent;
    auto it = condition_sent.find(item_id);
    if (it != condition_sent.end() && it->second.section == section)
    {
        float delta = new_condition - it->second.value;
        if (delta < 0.f) delta = -delta;
        if (delta < CONDITION_DELTA_THRESHOLD) return false;
    }
    condition_sent[item_id] = { section, new_condition };
    return true;
}

static void host_on_item_condition(XrrHost& host, u16 item_id, float new_condition, bool discrete)
{
    // Per-shot wear on a companion's or NPC's gun stays theirs to simulate.
    if (!host_own_item_to_voice(host, item_id) && !xrr_container_held_item(item_id)
        && !(discrete && host_voices_item(host, item_id)))
        return;

    if (!condition_changed_enough(item_id, new_condition)) return;
    xrr_broadcast_item_state(item_id, INV_F_CONDITION);
}

static void peer_on_item_condition(XrrPeer& peer, u16 item_id, float new_condition)
{
    const bool own = peer_own_item_to_voice(peer, item_id) != nullptr;
    u16 cont = 0;
    if (!own)
    {
        cont = peer_container_mutate_parent(peer, item_id);
        if (!cont) return;
    }

    if (!condition_changed_enough(item_id, new_condition)) return;
    if (own)
        send_inv_item_mutate_condition(peer, static_cast<u32>(item_id), new_condition);
    else
        xrr_send_container_mutate(cont, item_id, INV_F_CONDITION);
}

void xrr_on_item_condition_set(u16 item_id, float new_condition, bool discrete)
{
    if (XrrHost* host = xrr_host())
        host_on_item_condition(*host, item_id, new_condition, discrete);
    else if (XrrPeer* peer = xrr_peer())
        peer_on_item_condition(*peer, item_id, new_condition);
}

// Not the host's own items: player state rides the player channel, and reload
// scripts write it once per round.
void xrr_on_item_ammo_set(u16 item_id)
{
    if (!xrr_host()) return;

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

static void peer_on_alife_actor_item_release(XrrPeer& peer, u16 item_id, u16 parent_id)
{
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
            send_inv_item_remove(peer, static_cast<u32>(item_id), XRR_INV_RM_DEPLETED);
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
        CSE_Abstract* carrier = ai().alife().objects().object(cur, true);
        if (!carrier) return;
        cur = carrier->ID_Parent;
    }
}

void xrr_on_alife_actor_item_release(u16 item_id, u16 parent_id)
{
    if (xrr_host())
        xrr_on_host_alife_item_release(item_id, parent_id);
    else if (XrrPeer* peer = xrr_peer())
        peer_on_alife_actor_item_release(*peer, item_id, parent_id);
}

static bool own_gift_snapshot(u16 item_id, XrrItemSnapshot& snap)
{
    if (!g_pGameLevel) return false;

    CObject* obj = Level().Objects.net_Find(item_id);
    if (!obj)
    {
        Msg("![xrRazom][send-to] item %u not found locally", item_id);
        return false;
    }
    CInventoryItem* item = smart_cast<CInventoryItem*>(obj);
    if (!item)
    {
        Msg("![xrRazom][send-to] obj %u is not a CInventoryItem", item_id);
        return false;
    }

    // The UI can race a move out of the actor's inventory.
    CObject* actor_obj = Level().CurrentEntity();
    if (!actor_obj) return false;
    if (obj->H_Parent() != actor_obj)
    {
        Msg("![xrRazom][send-to] item %u parent is not the local actor", item_id);
        return false;
    }

    snap = XrrItemSnapshot::from_item(item);
    return !snap.section.empty();
}

static void write_give(XrrWriter& writer, u64 sender_netid, u64 target_netid, pcstr nick,
                       const XrrItemSnapshot& snap)
{
    writer.w_u8(XRR_INTENT_GIVE);
    writer.w_u64(sender_netid);
    writer.w_u64(target_netid);
    writer.w_str(nick);
    snap.write(writer);
}

void xrr_host_item_intent_give(XrrHost& host, u64 target_netid, u16 item_id)
{
    XrrItemSnapshot snap;
    if (!own_gift_snapshot(item_id, snap)) return;

    // Built before the transfer below moves the entity.
    XrrWriter writer;
    write_give(writer, 0, target_netid, host.net.get_nickname(), snap);

    if (target_netid == 0 || target_netid == host.net.get_my_snetid())
    {
        Msg("![xrRazom][send-to] host send-to-self ignored");
        return;
    }

    // Only a completed transfer completes the gift, as on the peer-giver path.
    // The ownership seam sends ITEM_MOVE ahead of GIVE on the same lane.
    const u16 avatar_h = host.net.dummies().avatar_id(target_netid);
    if (avatar_h == u16(-1) || !xrr_transfer_item(item_id, avatar_h, &snap))
    {
        Msg("![xrRazom][send-to] gift %s(%u) -> avatar of %llu could not be transferred "
            "— refused, kept", snap.section.c_str(), item_id, target_netid);
        return;
    }
    xrr_send_to(host, target_netid, XrrMsgType::ITEM_INTENT, writer.buf);

    Msg("[xrRazom][send-to] sent target=%llu sec=%s item=%u",
        target_netid, snap.section.c_str(), item_id);
}

void xrr_peer_item_intent_give(XrrPeer& peer, u64 target_netid, u16 item_id)
{
    XrrItemSnapshot snap;
    if (!own_gift_snapshot(item_id, snap)) return;

    XrrWriter writer;
    write_give(writer, peer.net.get_my_snetid(), target_netid, peer.net.get_nickname(), snap);

    xrr_mark_send_to_peer_transfer(item_id);
    xrr_send(peer, XrrMsgType::ITEM_INTENT, writer.buf);

    Msg("[xrRazom][send-to] sent target=%llu sec=%s item=%u",
        target_netid, snap.section.c_str(), item_id);
}

// The snapshot's item_id stays 0xFFFF, so the recipient spawns a fresh copy.
void xrr_item_intent_gift_section(XrrHost& host, u64 target_netid, pcstr section, float condition)
{
    if (!section || !*section)               return;
    if (target_netid == 0 || target_netid == host.net.get_my_snetid())
    {
        Msg("![xrRazom][use] gift-section %s: host cannot target itself", section);
        return;
    }

    XrrItemSnapshot snap;
    snap.section   = section;
    snap.condition = condition;

    XrrWriter writer;
    writer.w_u8(XRR_INTENT_GIVE);
    writer.w_u64(0);              // host-as-sender sentinel
    writer.w_u64(target_netid);
    writer.w_str("");             // empty nick = quiet grant
    snap.write(writer);
    xrr_send_to(host, target_netid, XrrMsgType::ITEM_INTENT, writer.buf);
    Msg("[xrRazom][use] gift-section %s cond=%.2f -> %llu", section, condition, target_netid);
}

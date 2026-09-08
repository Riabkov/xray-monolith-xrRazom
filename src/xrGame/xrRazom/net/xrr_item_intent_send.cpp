#include "stdafx.h"
#include "pch_script.h"
#include "xrr_net_manager.h"
#include "xrr_item_intent_send.h"
#include "../core/xrr_buf.h"
#include "../sync/xrr_container_sync.h"
#include "../sync/xrr_entity_release.h"
#include "../sync/xrr_trade_sync.h"
#include "../sync/xrr_send_to_peer.h"
#include "../sync/xrr_possession.h"   // xrr_transfer_item (host-as-giver gift)
#include "../sync/xrr_world_items.h"
#include "../sync/xrr_item_snapshot.h"
#include "../sync/xrr_item_se_data.h"
#include "../player/xrr_player_sync.h"  // xrr_enqueue_parts_resync / xrr_tick_pending_parts_resync decls
#include "Level.h"
#include "ai_space.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "xrServer_Objects_ALife.h"  // CSE_ALifeObject::flCanSave (ground-drop save exclusion)
#include "xrServer_Objects_ALife_Items.h"  // CSE_ALifeItemPDA::m_original_owner (own system PDA)
#include "inventory_item.h"
#include "PhysicsShellHolder.h"
#include "ai_object_location.h"
#include "Actor.h"
#include <unordered_map>
#include <steam/isteamnetworkingsockets.h>
#include "eatable_item.h"
#include "WeaponAmmo.h"
#include "WeaponMagazinedWGrenade.h"
#include "InventoryBox.h"     // xrr_host_container_held_item (in-container addon facts)
#include "entity_alive.h"     // xrr_host_container_held_item (corpse check)

static void send_item_drop(XrrNetManager* mgr, const XrrItemSnapshot& snap, float x, float y,
                           float z, u32 lvid, u16 gvid, u32 shared_id)
{
    XrrWriter w;
    w.w_u8(XRR_INTENT_DROP);
    w.w_f32(x); w.w_f32(y); w.w_f32(z);
    w.w_u32(lvid);
    w.w_u16(gvid);
    w.w_u32(shared_id);
    // Full item snapshot LAST (variable length): section, condition, addons,
    // upgrades, ammo AND the per-item se_object blob, so the host's materialised
    // copy is CSE-baked fully-formed. A bare section+condition wire made peer-
    // dropped items revert to their section default on the host (naked weapon after save-load).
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

// ── Delta-inventory senders (peer → host, ITEM_INTENT ops ADD/REMOVE/MUTATE) ─
// Each method is a no-op on host (host's own inventory is the authority) and
// when no session is active.  Wire layout matches handle_inv_item_op in
// xrr_rpc_player_sync.cpp.

static bool xrr_inv_send_ready(XrrNetManager* mgr)
{
    return mgr && mgr->is_session_active() && !mgr->is_host();
}

// Shared MUTATE prologue: gate on the peer-side send guard, then write the
// fixed header { op=2, peer_item_id, field mask }. Returns false when the
// caller should bail (host / no session). Field payload order must follow
// ascending mask-bit order — see handle_inv_item_op.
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
    // Ascending mask-bit order: AMMO_ELAPSED (0x04) then AMMO_TYPE (0x100).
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
    // se_object blob only — read LAST in handle_inv_item_op.
    if (!xrr_begin_inv_mutate(mgr, w, peer_item_id, INV_F_SE_DATA)) return;
    xrr_write_se_blob_field(w, se_blob);
    mgr->send_to_host_reliable(XrrMsgType::ITEM_INTENT, w.buf);
}

// ── Engine-bridge: item drop/pickup ──────────────────────────────────────────

void xrr_on_actor_item_drop(CInventoryItem* item)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active()) return;

    // Host: world item hooks (Process_event_reject) handle broadcast.
    if (mgr->is_host()) return;

    CObject* actor = Level().CurrentEntity();
    if (!actor) return;

    // xrRazom: PeerDb tracks ONLY the local player's inventory. CActor::OnItemDrop
    // also fires for a peer avatar (CXrrPeerAvatar is a CActor, no override), which
    // would mis-attribute an ITEM_INTENT REMOVE (unknown-pid drift storm). Skip only
    // a KNOWN non-actor owner — H_Parent may be cleared at drop time, so null must fall through.
    if (CObject* parent = item->object().H_Parent())
        if (Actor() && parent->ID() != Actor()->ID()) return;

    pcstr section = item->object().cNameSect().c_str();
    if (!section || !section[0]) return;

    const u16 obj_id       = item->object().ID();
    const u32 peer_item_id = static_cast<u32>(obj_id);

    // Never ask the host to put a use-animation prop anywhere. It tracks no copy
    // of one (xrr_on_actor_item_take refuses it), so a REMOVE would name an
    // unknown id — and the world arm below would ground a section that has no
    // cform, which is the shape that kills a host in Feel::Vision::o_new.
    if (xrr_section_is_anim_prop(section)) return;

    // Consumed eatable (medkit, food, drink) — the engine ejects the empty
    // husk via SetDropManual.  Skip the world-spawn message (no lootable
    // ghost on host), but still emit ITEM_INTENT REMOVE so host's PeerDb
    // drops the now-gone item without waiting for snapshot heartbeat.
    if (CEatableItem* eat = item->cast_eatable_item())
    {
        if (eat->Empty())
        {
            send_inv_item_remove(mgr, peer_item_id, XRR_INV_RM_CONSUMED);
            return;
        }
    }

    // Emptied ammo box (drained by reload/ammo-type switch) — engine ejects it via
    // SetDropManual. Inventory churn, not a ground drop: routing through world-spawn
    // made the host materialise a phantom full box under the peer, which the next
    // switch's fuzzy-pickup destroyed ("box respawns on every ammo switch" bug).
    if (CWeaponAmmo* ammo = smart_cast<CWeaponAmmo*>(&item->object()))
    {
        if (ammo->m_boxCurr == 0)
        {
            send_inv_item_remove(mgr, peer_item_id, XRR_INV_RM_DEPLETED);
            return;
        }
    }

    // Trade or container transfer: item moved to another owner, not the ground.
    // Mark went down just before TransferItem's GE_TRADE_SELL triggered this
    // OnItemDrop; that channel's own intent already carries the move. Skip DROP,
    // but emit REMOVE — else PeerDb keeps it and rejoin restores it to the actor too.
    if (xrr_is_trade_transfer(obj_id) || xrr_is_container_transfer(obj_id))
    {
        send_inv_item_remove(mgr, peer_item_id, XRR_INV_RM_TRANSFERRED);
        return;
    }

    // Peer-to-peer gift (RMB "Send To" submenu): xrr_item_intent_give marks the
    // item before it sends the intent. Skip the world-spawn channel — the item
    // is going to the recipient, not to the ground.
    if (xrr_is_send_to_peer_transfer(obj_id))
    {
        send_inv_item_remove(mgr, peer_item_id, XRR_INV_RM_TRANSFERRED);
        return;
    }

    // The HOST is detaching this item from our actor (a gift we sent, now
    // answered; any future host-stated move out). Possession change, not a drop —
    // a DROP intent would ask the host to ground the item it just handed to
    // someone else. PeerDb still needs the REMOVE: it has left our inventory either way.
    if (xrr_verb_is_moving_own_item(obj_id))
    {
        send_inv_item_remove(mgr, peer_item_id, XRR_INV_RM_TRANSFERRED);
        return;
    }

    // We are DESTROYING this entity: the detach is the GE_OWNERSHIP_REJECT the
    // teardown emits, not a drop — DROP would ask the host to ground the item being
    // destroyed. General predicate (not consume-specific): any local release lands
    // here. No REMOVE emitted — xrr_on_alife_actor_item_release sends it.
    if (xrr_release_in_flight(obj_id))
        return;

    const Fvector& pos = actor->Position();
    CGameObject* go = smart_cast<CGameObject*>(actor);
    u32 lvid = go ? go->ai_location().level_vertex_id() : 0;
    u16 gvid = go ? go->ai_location().game_vertex_id() : 0;

    // Once on the ground the item is host-authoritative: host re-spawns it
    // (JOIN_WORLD_ITEMS/ITEM_SPAWN) after every transition/rejoin. Exclude the local
    // copy from the peer's saves, or the cross-level autosave resurrects it alongside
    // the host's re-send (ground-item dupe). xrr_on_actor_item_take restores the flag on pickup.
    if (const CALifeSimulator* alife = ai().get_alife())
        if (CSE_Abstract* se = alife->objects().object(obj_id, true))
            if (CSE_ALifeObject* ao = smart_cast<CSE_ALifeObject*>(se))
                ao->m_flags.set(CSE_ALifeObject::flCanSave, FALSE);

    // World-item channel: id is the SHARED id, so host transfers its avatar-held
    // entity to the world — or promotes a peer-minted leased id into one. Full
    // snapshot is the mandatory refresh so a dropped modified weapon keeps
    // addons/upgrades/ammo through a host save-load. No host→dropper echo needed.
    send_item_drop(mgr, XrrItemSnapshot::from_item(item), pos.x, pos.y, pos.z,
                              lvid, gvid, peer_item_id);

    // Delta-inventory channel: host updates PeerDb for this peer. TRANSFERRED is
    // literal — DROP rides ahead on the same reliable stream, so by the time host
    // handles REMOVE the entity is re-parented to the world and the handler's parent
    // test makes the destroy a no-op. Only consumed/depleted still destroy the copy.
    send_inv_item_remove(mgr, peer_item_id, XRR_INV_RM_TRANSFERRED);
}

void xrr_on_actor_item_take(CInventoryItem* item)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active()) return;

    // Host: world item hooks (Process_event_ownership) handle broadcast.
    if (mgr->is_host()) return;

    CObject* actor = Level().CurrentEntity();
    if (!actor) return;

    pcstr section = item->object().cNameSect().c_str();
    if (!section || !section[0]) return;

    // The animation that spawned this prop will consume it here, locally, within
    // the second. Reporting it would have the host mint an avatar copy whose only
    // remaining lifecycle is our REMOVE — and if the session ends inside that
    // window, the copy outlives the animation as a phantom in PeerDb.
    if (xrr_section_is_anim_prop(section)) return;

    // xrRazom: PeerDb tracks ONLY the local player's inventory. CXrrPeerAvatar is a
    // CActor with no OnItemTake override, so this also fires for a peer avatar —
    // without the owner check its fallback-spawned gear is mis-attributed here,
    // poisoning PeerDb (duplicated gear on rejoin). Same guard as xrr_actor_owned_item.
    CObject* parent = item->object().H_Parent();
    if (!parent || !Actor() || parent->ID() != Actor()->ID()) return;

    const u16 obj_id       = item->object().ID();
    const u32 peer_item_id = static_cast<u32>(obj_id);

    // Entering the actor's inventory: make the SE saveable again. Ground items
    // carry flCanSave=FALSE from the world-item channel (host-authoritative while
    // on the ground); left FALSE, the item silently vanishes from the peer's own
    // saves. No-op for items that never went through the ground channel.
    if (const CALifeSimulator* alife = ai().get_alife())
        if (CSE_Abstract* se = alife->objects().object(obj_id, true))
            if (CSE_ALifeObject* ao = smart_cast<CSE_ALifeObject*>(se))
                ao->m_flags.set(CSE_ALifeObject::flCanSave, TRUE);

    // This seam does not send TAKE_GROUND: a routed pickup's intent already left
    // via SendPickUpEvent, and trade/container/gift acquisitions carry their own
    // intent (markers read by the drop bridge / container hooks). What remains here
    // is ITEM_INTENT ADD — without it, anything acquired mid-session vanishes on rejoin.
    const XrrItemSnapshot snap = XrrItemSnapshot::from_item(item);
    const u8 slot  = static_cast<u8>(std::min(item->CurrSlot(), u16(0xFE)));
    const u8 place = static_cast<u8>(item->CurrPlace());
    send_inv_item_add(mgr, peer_item_id, snap, slot, place);
}

// ── Inventory-mutation bridge guard ─────────────────────────────────────────
// True when item_id is a CInventoryItem parented to the local actor. Seams fire
// for any inventory owner (actor, NPC, mirror), but PeerDb tracks only the
// actor's — peer reports MUTATE upward, host states ITEM_STATE downward to mirrors.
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

// Host-only: a live item nobody holds. The host is the only machine that ever
// states a ground item, and vanilla writes them routinely — bind_item's and
// item_device's first-update restore puts the save's condition / uses back on
// every degradable item that comes online, two seconds after peers received its
// spawn from the CSE. Without this, that write stays host-local.
static CInventoryItem* xrr_host_free_standing_item(u16 item_id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host()) return nullptr;
    CObject* obj = Level().Objects.net_Find(item_id);
    CInventoryItem* itm = obj ? smart_cast<CInventoryItem*>(obj) : nullptr;
    return (itm && !itm->object().H_Parent()) ? itm : nullptr;
}

// The gate above answers "is this mine"; this one answers "is this mine to SAY".
// They differ for one host-issued verb apply: the peer is replaying an instruction
// authored by the host, so reporting it back is noise that lands ahead of the ADD
// (false "drift"). Inert on the host: only the peer's move verb arms the flag.
static CInventoryItem* xrr_own_item_to_voice(u16 item_id)
{
    if (xrr_verb_applying()) return nullptr;
    CInventoryItem* itm = xrr_actor_owned_item(item_id);
    if (!itm) itm = xrr_host_free_standing_item(item_id);
    // A use-animation prop is never a fact worth voicing: it lives for the length
    // of one animation and the script that spawned it consumes it. Voicing its
    // mutations would name an item the other side deliberately does not track.
    if (itm && xrr_section_is_anim_prop(itm->object().cNameSect().c_str())) return nullptr;
    return itm;
}

// Host-only widening of the gate above for ADDON seams: the host can flip a
// weapon's addon bitfield while it sits in a BOX or CORPSE (vanilla Detach fires
// wherever the weapon lives). The actor-owned gate alone drops an in-place GL
// detach, leaving peers with the launcher attached. Live NPCs stay excluded.
static bool xrr_host_container_held_item(u16 item_id)
{
    CObject* obj = Level().Objects.net_Find(item_id);
    CInventoryItem* itm = obj ? smart_cast<CInventoryItem*>(obj) : nullptr;
    if (!itm) return false;
    CObject* parent = itm->object().H_Parent();
    if (!parent) return false;
    if (smart_cast<CInventoryBox*>(parent)) return true;
    CEntityAlive* ea = smart_cast<CEntityAlive*>(parent);
    return ea && !ea->g_Alive();
}

// ── Engine-bridge: inventory slot/place change ──────────────────────────────
// Fires from CInventory::Slot/Belt/Ruck after m_ItemCurrPlace updates.
// Carries the new slot + place atomically (one MUTATE with both bits set
// via send_inv_item_mutate_slot_place).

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

// ── Engine-bridge: weapon reload (magazine fill + ammo box consumption) ─────

void xrr_on_weapon_reload(u16 weapon_id, u16 new_ammo_elapsed, u8 ammo_type,
                          u16 box_id, u16 box_count)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active()) return;
    if (!xrr_own_item_to_voice(weapon_id)) return;

    if (mgr->is_host())
    {
        // GL weapons included: the emitter reads the live weapon's canonical
        // magazines, so one call covers primary + underbarrel without repeating
        // the PerformSwitchGL correction below.
        xrr_broadcast_item_state(weapon_id, INV_F_AMMO_ELAPSED | INV_F_AMMO_TYPE | INV_F_GL_GRENADES);
        if (box_id != 0 && box_count > 0)
            xrr_broadcast_item_state(box_id, INV_F_COUNT);
        return;
    }

    // A reload commits a pending ammo-type switch (m_set_next_ammoType_on_reload) —
    // sync count + type together. GL weapons: PerformSwitchGL's swap means the
    // engine-passed new_ammo_elapsed/ammo_type are the GL magazine, not primary —
    // recompute both from the live weapon or "load GL, then transition" loses it.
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

    // Box still in inventory after reload — sync remaining count.
    // Depleted boxes are dropped via SetDropManual → CActor::OnItemDrop
    // → the drop bridge emits REMOVE for the empty husk.
    if (box_id != 0 && box_count > 0)
        send_inv_item_mutate_count(mgr, static_cast<u32>(box_id), box_count);
}

// ── Engine-bridge: underbarrel GL grenade count change (load OR fire) ────────
// The reload seam above covers loading; this covers firing (LaunchGrenade), which
// bypasses ReloadMagazine. Either way, report the live canonical GL so host PeerDb
// tracks an emptied launcher and doesn't restore a phantom round on rejoin.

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

// ── Engine-bridge: weapon addon (scope / silencer / GL) change ──────────────

void xrr_on_weapon_addon_change(u16 weapon_id, u8 new_state)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active()) return;
    if (mgr->is_host())
    {
        // Actor-held OR box/corpse-held (in-container addon change) — see
        // xrr_host_container_held_item.
        if (xrr_own_item_to_voice(weapon_id) || xrr_host_container_held_item(weapon_id))
            xrr_broadcast_item_state(weapon_id, INV_F_ADDON_STATE);
        return;
    }
    if (!xrr_own_item_to_voice(weapon_id)) return;
    send_inv_item_mutate_addon_state(mgr, static_cast<u32>(weapon_id), new_state);
}

// ── Engine-bridge: weapon addon attached (CWeaponMagazined::Attach) ─────────
// SP attach chokepoint — the addon item is DestroyObject'd from the actor's
// inventory and absorbed into the weapon's addon_state bitfield. Both deltas
// must reach host atomically: bitfield mutation and removal of the consumed item.

void xrr_on_weapon_addon_attached(u16 weapon_id, u8 new_addon_state,
                                   u16 consumed_item_id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active()) return;
    if (mgr->is_host())
    {
        // Only the bitfield: the consumed addon's disappearance rides the destroy
        // hook (ITEM_REMOVE(DESTROY)) — its container arm covers in-box/corpse the
        // same way the actor/avatar arm covers a player. Actor-held OR box/corpse-
        // held: in-place attach onto a weapon inside a container mirrors the detach seam.
        if (xrr_own_item_to_voice(weapon_id) || xrr_host_container_held_item(weapon_id))
            xrr_broadcast_item_state(weapon_id, INV_F_ADDON_STATE);
        return;
    }
    if (!xrr_own_item_to_voice(weapon_id)) return;
    send_inv_item_mutate_addon_state(mgr, static_cast<u32>(weapon_id), new_addon_state);
    // The addon was absorbed into the weapon's bitfield — the item is gone.
    send_inv_item_remove(mgr, static_cast<u32>(consumed_item_id), XRR_INV_RM_CONSUMED);
}

// ── Engine-bridge: weapon addon detached (CWeaponMagazined::Detach) ─────────
// Mirror of the attach seam. Just the bitfield: the addon spawning back into the
// owner is a creation, and both machines already have a channel for that (peer's
// OnItemTake→ADD, host's own creation seam) — SECTION-SWAP and IN-PLACE detach differ here.

void xrr_on_weapon_addon_detached(u16 weapon_id, u8 new_addon_state)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active()) return;
    if (mgr->is_host())
    {
        // Actor-held OR box/corpse-held: the in-place GL detach inside a
        // container is exactly the case the actor-only gate dropped — see
        // xrr_host_container_held_item.
        if (xrr_own_item_to_voice(weapon_id) || xrr_host_container_held_item(weapon_id))
            xrr_broadcast_item_state(weapon_id, INV_F_ADDON_STATE);
        return;
    }
    if (!xrr_own_item_to_voice(weapon_id)) return;
    send_inv_item_mutate_addon_state(mgr, static_cast<u32>(weapon_id), new_addon_state);
}

// ── Engine-bridge: item upgrade installed (mechanic) ────────────────────────

void xrr_on_item_upgrade_installed(u16 item_id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active()) return;

    CInventoryItem* itm = xrr_own_item_to_voice(item_id);
    if (!itm) return;

    if (mgr->is_host())
    {
        xrr_broadcast_item_state(item_id, INV_F_UPGRADES);
        return;
    }

    const CInventoryItem::Upgrades_type& upgs = itm->upgardes();
    xr_vector<xr_string> upgrades;
    upgrades.reserve(upgs.size());
    for (const auto& upg : upgs)
        upgrades.emplace_back(upg.c_str());

    send_inv_item_mutate_upgrades(mgr, static_cast<u32>(item_id), upgrades);
}

// ── Engine-bridge: CEatableItem remaining uses changed ──────────────────────
// Shared by CEatableItem::UseBy (engine consume path) and
// CScriptGameObject::SetRemainingUses (Lua toolkit / ingredient discharge).
// NPCs eat food + use medkits in their schemes — must filter to actor-owned.

void xrr_on_remaining_uses_changed(u16 item_id, u8 new_uses)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active()) return;
    if (!xrr_own_item_to_voice(item_id)) return;
    if (mgr->is_host())
    {
        xrr_broadcast_item_state(item_id, INV_F_REMAINING_USES);
        return;
    }
    send_inv_item_mutate_remaining_uses(mgr, static_cast<u32>(item_id), new_uses);
}

// ── Deferred per-item parts (se_object) resync ──────────────────────────────
// The Lua-side se_object table (per-part condition, mod state) is invisible to
// engine item sync, so a plain condition MUTATE leaves it stale. se_save_var routes
// every write here, deferred ~100ms to coalesce a frame's rewrites into one capture.
struct XrrPendingPartsResync { u16 item_id; u32 ready_at_ms; };
static xr_vector<XrrPendingPartsResync> s_pending_parts_resync;

void xrr_enqueue_parts_resync(u16 item_id)
{
    // Reached for every se_object write on an item, solo included, where nothing
    // drains the queue — refuse here rather than accumulate.
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active()) return;

    const u32 ready = Device.dwTimeGlobal + 100;   // a later frame, after set_parts_con
    for (auto& e : s_pending_parts_resync)
        if (e.item_id == item_id) { e.ready_at_ms = ready; return; }   // coalesce bursts
    s_pending_parts_resync.push_back({ item_id, ready });
}

void xrr_tick_pending_parts_resync()
{
    if (s_pending_parts_resync.empty()) return;

    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active())
    {
        s_pending_parts_resync.clear();   // no session — drop
        return;
    }

    const u32 now = Device.dwTimeGlobal;
    // Index-based; each entry is COPIED before acting on it: capturing a blob runs
    // Lua (the parts mint), whose se_save_var write re-enters xrr_enqueue_parts_resync
    // and can reallocate this very vector. Compaction still holds — write never
    // overtakes read; an entry appended mid-pass is simply visited by this pass.
    size_t write = 0;
    for (size_t read = 0; read < s_pending_parts_resync.size(); ++read)
    {
        const XrrPendingPartsResync e = s_pending_parts_resync[read];
        if (now < e.ready_at_ms)
        {
            s_pending_parts_resync[write++] = e;   // not ready — keep
            continue;
        }
        // Ownership decides the voice. Host: its own inventory OR box/corpse (same
        // widening as the ADDON seams). Peer: its own inventory only. The rest drops
        // silently by design — live NPC stock converges via its own channel, ground
        // items via world-items; a gone pid inside the defer window would trip drift-recovery.
        const u16 id = e.item_id;
        if (mgr->is_host())
        {
            if (xrr_actor_owned_item(id) || xrr_host_container_held_item(id))
                xrr_broadcast_item_state(id, INV_F_SE_DATA);
        }
        else if (xrr_actor_owned_item(id))
        {
            send_inv_item_mutate_se(mgr, static_cast<u32>(id),
                                        xrr_capture_item_se_blob(id));
        }
        // ready entries are processed (or dropped) — not carried forward
    }
    s_pending_parts_resync.erase(s_pending_parts_resync.begin() + write,
                                 s_pending_parts_resync.end());
}

// ── Engine-bridge: CInventoryItem condition set ─────────────────────────────
// The Lua chokepoint (workshop/field repair/degrade), per-shot ChangeCondition,
// and periodic tickers all funnel here. Rate-capped to jumps >=1% off the wire so
// workshop writes propagate and drift catches up; per-part table queues separately.

// Session-scoped, cleared by xrr_item_condition_cap_clear() from end_session.
static std::unordered_map<u16, float> s_item_condition_sent;

void xrr_item_condition_cap_clear()
{
    s_item_condition_sent.clear();
}

void xrr_on_item_condition_set(u16 item_id, float new_condition, bool discrete)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active()) return;
    if (!xrr_own_item_to_voice(item_id)) return;

    const float CONDITION_DELTA_THRESHOLD = 0.01f;

    auto it = s_item_condition_sent.find(item_id);
    if (it != s_item_condition_sent.end())
    {
        float delta = new_condition - it->second;
        if (delta < 0.f) delta = -delta;
        if (delta < CONDITION_DELTA_THRESHOLD) return;
    }
    s_item_condition_sent[item_id] = new_condition;

    // Same rate cap on both sides — the host's battery drain is no more worth a
    // message than the peer's.
    if (mgr->is_host())
        xrr_broadcast_item_state(item_id, INV_F_CONDITION);
    else
        send_inv_item_mutate_condition(mgr, static_cast<u32>(item_id), new_condition);
}

// ── Engine-bridge: alife release for an actor-owned item ────────────────────
// Walks the alife parent chain so attached scopes (parent=weapon, weapon's
// parent=actor) resolve through their carrier. Catches workshop ingredient
// consumption, depleted toolkits, addons, degrade-to-zero — bypasses OnItemDrop.

void xrr_on_alife_actor_item_release(u16 item_id, u16 parent_id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active()) return;

    // Host arm: an alife release is the OTHER way an item dies — never reaches
    // Process_event_destroy, so the destroy hook's container arm can't see it.
    // Exactly the section-swap detach path (alife_clone_weapon ends in alife_release,
    // _g_patches.script) — without this arm, other machines keep the old weapon as a ghost.
    if (mgr->is_host())
    {
        xrr_on_host_alife_item_release(item_id, parent_id);
        return;
    }
    // Read g_actor directly: Actor() asserts on Level().game which is NULL
    // during xrServer::Connect → CALifeStorageManager::load, where stale-entity
    // purges still drive this hook before the actor (or game object) exists.
    extern CActor* g_actor;
    if (!g_actor || !ai().get_alife()) return;

    const u16 actor_id = g_actor->ID();
    if (parent_id == u16(-1)) return;     // unparented (ground item, etc.)
    if (item_id   == actor_id) return;    // actor's own release — children handle themselves

    // Walk up the alife parent chain (bounded to avoid pathological loops)
    // so attached scopes / nested containers still resolve to the actor.
    u16 cur = parent_id;
    for (int hops = 0; hops < 8 && cur != u16(-1); ++hops)
    {
        if (cur == actor_id)
        {
            // Server-side destruction (workshop ingredient, depleted toolkit,
            // degrade-to-zero, absorbed addon, the pre-swap weapon a
            // `menu_scope` detach clones away from) — the entity genuinely died.
            send_inv_item_remove(mgr, static_cast<u32>(item_id), XRR_INV_RM_DEPLETED);
            // Send-side of the ghost-tracking question: host logs REMOVE only when
            // it destroys something, so "no line" there was ambiguous between "never
            // sent" and "arrived and no-op'd" — this half disambiguates it. Capped:
            // an ammo aggregation pass releases boxes in bursts.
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

// ── Peer-to-peer item gift (ITEM_INTENT GIVE) ───────────────────────────────
// Inventory RMB "Send To" submenu calls this on the source side.  Mirrors
// container_release_item's destruction path (xrr_container_sync.cpp:362-385).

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

    // Verify the item is in our actor's inventory (not a corpse, container,
    // or NPC we're trading with) — guards against UI race conditions.
    CObject* actor_obj = Level().CurrentEntity();
    if (!actor_obj) return;
    if (obj->H_Parent() != actor_obj)
    {
        Msg("![xrRazom][send-to] item %u parent is not the local actor", item_id);
        return;
    }

    const XrrItemSnapshot snap = XrrItemSnapshot::from_item(item);
    if (snap.section.empty()) return;

    // Build wire payload BEFORE destroying the item (the snapshot already
    // captured everything, but we keep the order obvious).
    const u64 sender_netid = mgr->is_host() ? u64(0) : mgr->get_my_snetid();

    XrrWriter w;
    w.w_u8(XRR_INTENT_GIVE);
    w.w_u64(sender_netid);
    w.w_u64(target_netid);
    w.w_str(mgr->get_nickname());   // recipient shows "<nick> sent you an item!"
    snap.write(w);   // snapshot carries the per-item se_object blob (from_item)

    // Mark in-flight so the OnItemDrop bridge — if it fires while the item
    // leaves our inventory — checks xrr_is_send_to_peer_transfer and skips the
    // DROP intent, so no ground ghost spawns under the sender.
    xrr_mark_send_to_peer_transfer(item_id);

    // ── Send BEFORE the local teardown ───────────────────────────────────────
    // Destroy-then-send destroys the entity the gift is meant to move: our inline
    // GE_DESTROY → REMOVE would reach the host ahead of this message and find the
    // item still ours. Host-as-giver: transfer + ITEM_MOVE first, or the recipient adopt-squats.
    bool moved = false;
    if (mgr->is_host())
    {
        // Self-targeting can't happen via the UI (host's own actor isn't in
        // its own dummy registry), but guard defensively against both 0 and
        // own snetid sentinels — the host is never a valid target on the
        // host's own send path.
        if (target_netid == 0 || target_netid == mgr->get_my_snetid())
        {
            Msg("![xrRazom][send-to] host send-to-self ignored");
            return;
        }

        // Host as giver: this IS the shared entity, so hand it to the recipient's
        // avatar instead of destroying it — same entity, id intact. Only a non-live
        // recipient avatar falls back to a destroy. The transfer's ownership seam
        // states the ITEM_MOVE during the transfer, preceding the gift relay on the same lane.
        const u32 avatar_h = mgr->dummies().host_id(target_netid);
        if (avatar_h != 0)
            moved = xrr_transfer_item(item_id, static_cast<u16>(avatar_h),
                                      nullptr, &snap);
        if (!moved)
            Msg("![xrRazom][send-to] gift %s(%u) -> avatar of %llu could not be transferred "
                "— destroying our copy, recipient spawns its own",
                snap.section.c_str(), item_id, target_netid);

        mgr->send_rpc_to(target_netid, XrrMsgType::ITEM_INTENT, w.buf);
    }
    else
    {
        mgr->send_to_host_reliable(XrrMsgType::ITEM_INTENT, w.buf);
    }

    // HOST ONLY: fallback for a transfer it tried and could not complete — it owns
    // the entity, so destroying it is its decision. A peer must never land here: it
    // does NOTHING locally, only sends the intent and applies the returning
    // ITEM_MOVE — destroying its copy at click time would orphan later facts about that id.
    if (mgr->is_host() && !moved)
    {
        if (const CALifeSimulator* alife_const = ai().get_alife())
        {
            if (alife_const->objects().object(item_id, true))
                xrr_release_entity(item_id);
        }
    }

    Msg("[xrRazom][send-to] sent target=%llu sec=%s item=%u moved=%d",
        target_netid, snap.section.c_str(), item_id, moved ? 1 : 0);
}

// Host-sourced synthesized gift — see the declaration comment. No entity moves
// and no transfer is attempted: the payload deliberately carries item_id 0xFFFF
// so the recipient's presence/adopt checks fall through to a fresh local spawn.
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
    w.w_str("");             // empty nick = quiet grant, no gift tip
    snap.write(w);
    mgr->send_rpc_to(target_netid, XrrMsgType::ITEM_INTENT, w.buf);
    Msg("[xrRazom][use] gift-section %s cond=%.2f -> %llu", section, condition, target_netid);
}

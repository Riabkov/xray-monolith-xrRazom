#include "stdafx.h"
#include "pch_script.h"
#include "xrr_mirror_registry.h"
#include "../net/xrr_net_manager.h"
#include "../core/xrr_buf.h"
#include "../sync/xrr_entity_release.h"
#include "../sync/xrr_possession.h"      // xrr_avatar_gear_pending
#include "ai/stalker/ai_stalker.h"
#include "Inventory.h"
#include "inventory_item.h"
#include "Weapon.h"
#include "WeaponMagazined.h"
#include "ai_space.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "CustomMonster.h"
#include "InventoryOwner.h"
#include "ai_object_location.h"
#include "Level.h"
#include "xrServer.h"
#include "xrMessages.h"
#include "xrServer_Objects_Abstract.h"
#include "xrServer_Objects_ALife_Monsters.h"
#include <algorithm>

// ── Mirror weapon spawn / activate / addon state (peer-side) ─────────────────

// Pending-arm deadline. The drain re-tries reconcile_active_weapon each tick while the
// desired weapon appears in the NPC's inventory — snapshot landing plus the weapon CObject
// coming online, several ticks on a dense join wave. Past this deadline the arm gives up
// and reports; it comfortably clears the host's deferred snapshot broadcast (≤3 s).
static constexpr u32 ACTIVATE_TIMEOUT_MS = 6000u;

// ── Mirror weapon magazine refill (peer-side fire sync) ───────────────────────

// CInventoryOwner, not CAI_Stalker: the actor-class peer avatar replays shots
// through the same channel (handle_actor_shots → fire_mirror_shells).
void MirrorRegistry::refill_weapon(CInventoryOwner* st, bool force)
{
    if (!st) return;

    CWeaponMagazined* w = smart_cast<CWeaponMagazined*>(st->inventory().ActiveItem());
    if (!w) return;

    // If magazine has enough ammo, no refill needed. The host's GOAP reload + ammo-box
    // top-up (CObjectActionReload / try_advance_ammo) is dead on mirrors, so without a
    // forced top-up on the host's reload edge the mirror's magazine drifts down and can
    // empty mid-burst. force=true bypasses this threshold for exactly that case.
    if (!force && w->GetAmmoElapsed() >= 5) return;

    // Refill magazine to full — prevents VERIFY(m_magazine.size()) failure in FireTrace
    // This is a visual-only sync: mirror bullets don't deal damage (SendHitAllowed guard).
    // No log here: fire_mirror_shells force-calls this per shell (hot path) — a Msg would spam.
    w->RefillMagazineForMirror();
}

// ── Mirror weapon state management (peer-side) ─────────────────────────────────

void MirrorRegistry::release_weapon(u16 client_id)
{
    auto it = m_weapons.find(client_id);
    if (it == m_weapons.end()) return;

    u16 item_id = it->second.item_id;

    // The registry check catches a weapon already released elsewhere (NPC AI
    // dropping a bolt). Release through xrr_release_entity, not alife->release():
    // GE_DESTROY detaches and destroys the addon children first, where a raw
    // release orphans the live CObject and recycles its id under it.
    if (g_pGameLevel && Level().Server && ai().get_alife()
        && ai().get_alife()->objects().object(item_id, true))
    {
        xrr_release_entity(item_id);
        Msg("[xrRazom][Client] release_weapon: client_id=%u item_id=%u", client_id, item_id);
    }
    m_weapons.erase(it);
}

// Duty 4 — see the header for why this is not release_weapon.
u16 MirrorRegistry::forget_weapon_item(u16 item_id)
{
    for (auto it = m_weapons.begin(); it != m_weapons.end(); ++it)
    {
        // MirrorWeapon::item_id defaults to 0, not 0xffff — an entry still at 0
        // has never been bound to an entity by reconcile_active_weapon, so it
        // names nothing and must not be matched by a query for id 0.
        if (it->second.item_id == 0 || it->second.item_id != item_id) continue;
        const u16 cid = it->first;
        Msg("[xrRazom][possess] forget_weapon_item: client_id=%u item_id=%u (%s) moved out by the "
            "verb — tracking dropped, entity NOT destroyed",
            cid, item_id, it->second.section.c_str());
        m_weapons.erase(it);
        return cid;
    }
    return u16(-1);
}

// Resolve a tracked entry against the owner's online items, id-keyed: once
// reconcile has bound item_id only that exact object satisfies the entry, since
// a bare section match could claim a DIFFERENT copy of the same section (an
// avatar with a real inventory can hold two). The section search remains for
// unbound entries (0 = never bound, u16(-1) = reset on a section change) and as
// the re-bind when the bound entity left the inventory — a snapshot re-apply
// releases old ids and spawns new ones, and a strict id match there would leave
// the mirror unarmed until the next WEAPON_CHANGE.
static CInventoryItem* find_desired_item(const MirrorWeapon& w, CInventoryOwner* io)
{
    const u16  bound      = w.item_id;
    const bool have_bound = bound != 0 && bound != u16(-1);
    CInventoryItem* by_section = nullptr;
    for (CInventoryItem* item : io->inventory().m_all)
    {
        if (!item) continue;
        if (have_bound && item->object().ID() == bound)
            return item;
        if (!by_section && w.section == item->object().cNameSect().c_str())
            by_section = item;
    }
    return by_section;
}

// Make the desired weapon the active item, using an item ALREADY in the NPC's inventory —
// the vanilla model: weapons live in the inventory, "switching weapons" is Activate(slot) /
// strapped_mode, never create/destroy. False while it isn't in the inventory yet.
bool MirrorRegistry::reconcile_active_weapon(u16 client_id)
{
    auto wit = m_weapons.find(client_id);
    if (wit == m_weapons.end()) return true;        // nothing desired

    if (!g_pGameLevel) return false;
    CObject* obj = Level().Objects.net_Find(client_id);
    if (!obj) return false;
    CInventoryOwner* io = smart_cast<CInventoryOwner*>(obj);
    if (!io) return false;

    const u8 slot = wit->second.slot;

    // slot 0 = holstered: nothing active. The weapon stays in inventory (vanilla).
    if (slot == 0)
    {
        io->inventory().Activate(0);
        return true;
    }
    if (wit->second.section.empty()) return true;

    // Find the desired weapon already in the inventory — id-keyed via
    // find_desired_item, section only as the binding/re-bind step.
    CInventoryItem* found = find_desired_item(wit->second, io);
    if (!found) return false;                        // not in inventory yet

    // Force it into the active slot and activate. strict_placement writes m_slots[slot]
    // directly, so it wins regardless of BaseSlot — no destructive slot-strip needed
    // (mirrors carry no default supplies post-0093b546).
    io->inventory().Slot(slot, found, /*bNotActivate*/true, /*strict_placement*/true);
    io->inventory().Activate(slot);

    if (CWeapon* wpn = smart_cast<CWeapon*>(found))
    {
        wpn->SetAddonsState(wit->second.addon_state);
        wpn->InitAddons();              // re-load addon-derived params (e.g. GL launch speed)
        wpn->UpdateAddonsVisibility();  // refresh world-model bones (silencer/scope/GL)
    }
    wit->second.item_id = found->object().ID();

    if (io->inventory().GetActiveSlot() == slot)
    {
        CInventoryItem* active = io->inventory().ActiveItem();
        if (active && active->object().ID() == wit->second.item_id)
            return true;
    }
    return false;
}

// A peer avatar is a player dummy on either side of the wire.
static bool mirror_is_avatar(u16 client_id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    return mgr && (mgr->is_host() ? mgr->dummies().is_dummy(client_id)
                                  : mgr->dummies().is_dummy_local(client_id));
}

// Mints the peer's own bolt for an avatar — a machine-local prop that rides no
// channel and claims no host identity. Refuses for an NPC mirror, which always
// has a host correction inbound.
void MirrorRegistry::spawn_weapon_entity(u16 client_id)
{
    auto wit = m_weapons.find(client_id);
    if (wit == m_weapons.end() || wit->second.section.empty()) return;
    if (!g_pGameLevel) return;

    // CGameObject, not CCustomMonster: player avatars are CActor-derived — a
    // SIBLING of CCustomMonster — and get their weapon only through
    // PLAYER_EQUIPPED → ensure_weapon → here. Everything used below lives on
    // CGameObject anyway.
    CGameObject* owner = smart_cast<CGameObject*>(Level().Objects.net_Find(client_id));
    if (!owner) return;

    // By value: spawn_item below can rehash m_weapons out from under `wit`.
    const xr_string section = wit->second.section;

    XrrNetManager* mgr = XrrNetManager::get();

    if (mirror_is_avatar(client_id))
    {
        // The bolt has no shared identity to claim: every stalker mints its own
        // in CInventoryOwner::spawn_supplies, so it never rides the join facts
        // and waiting for it waits forever. Mint it as the engine does — a
        // non-alife child, cosmetic on this machine. Not free: spawn_item draws
        // a host-leased id through PerformIDgen (xrServer.h:183), so it is
        // minted once per avatar and tracked below like any other arm.
        //
        // PEER SIDE ONLY — on the host the avatar's inventory is the
        // authoritative one xrr_materialize_avatar_inventory reconciles against
        // and a corpse hands out when looted. A bolt-like section outside the
        // two keeps the refusal below, which is today's behaviour.
        if (xrr_section_is_bolt(section.c_str()) && mgr && !mgr->is_host())
        {
            // queue_arm clears `spawned` on a re-arm, so a second PLAYER_EQUIPPED
            // arriving before this mint lands would mint again and leave a
            // permanent duplicate. The server entity's child list is the latch
            // owner_already_holds_desired cannot be yet: spawn_item's packet is
            // processed inline, so the child is parented before the CObject exists.
            if (CSE_Abstract* ase = xrr_server_entity(client_id))
                for (u16 child : ase->children)
                    if (CSE_Abstract* c = xrr_server_entity(child))
                        if (section == c->s_name.c_str())
                            return;

            Level().spawn_item(section.c_str(), owner->Position(),
                               owner->ai_location().level_vertex_id(), client_id);
            Msg("[xrRazom][possess] avatar %u minted a local %s (machine-local prop — "
                "the player's own bolt is never replicated)",
                client_id, section.c_str());
            return;
        }

        Msg("![xrRazom][possess] weapon arm for avatar %u (%s) found no inventory item — "
            "NOT minting one; the avatar's real inventory is the only source",
            client_id, section.c_str());
        return;
    }

    // A mint would land in the mirror's active slot, which the Npc reconcile may
    // not release (ruck ids only), so it would outlive every host correction.
    Msg("![xrRazom][Client] mirror weapon NOT minted for NPC %u (%s) — waiting for "
        "the host's inventory snapshot; empty-handed until it lands",
        client_id, section.c_str());
}

// True when the desired weapon is already in this owner's inventory — i.e. the
// arm is an activation problem, never a materialisation one. Every mirror class,
// id-keyed via find_desired_item.
bool MirrorRegistry::owner_already_holds_desired(u16 client_id) const
{
    auto wit = m_weapons.find(client_id);
    if (wit == m_weapons.end() || wit->second.section.empty()) return false;
    if (!g_pGameLevel) return false;
    CInventoryOwner* io = smart_cast<CInventoryOwner*>(Level().Objects.net_Find(client_id));
    if (!io) return false;
    return find_desired_item(wit->second, io) != nullptr;
}

void MirrorRegistry::queue_arm(u16 client_id)
{
    for (auto& e : m_pending_slot_activations)
        if (e.client_id == client_id)
        {
            e.spawned     = false;
            e.deadline_ms = Device.dwTimeGlobal + ACTIVATE_TIMEOUT_MS;
            return;
        }
    m_pending_slot_activations.push_back({ client_id, false, Device.dwTimeGlobal + ACTIVATE_TIMEOUT_MS });
}

void MirrorRegistry::rearm(u16 client_id)
{
    if (m_weapons.find(client_id) == m_weapons.end()) return;   // nothing desired yet
    if (reconcile_active_weapon(client_id)) return;
    // queue_arm clears `spawned` and pushes the deadline, so a second snapshot edge
    // arriving mid-arm would re-mint the fallback and mute the arm-timeout
    // diagnostic. Let the in-flight entry finish.
    for (const auto& e : m_pending_slot_activations)
        if (e.client_id == client_id) return;
    queue_arm(client_id);
}

void MirrorRegistry::cancel_pending_arm(u16 client_id)
{
    m_pending_slot_activations.erase(
        std::remove_if(m_pending_slot_activations.begin(), m_pending_slot_activations.end(),
            [client_id](const PendingSlotActivate& e) { return e.client_id == client_id; }),
        m_pending_slot_activations.end());
    m_pending_weapon_changes.erase(
        std::remove_if(m_pending_weapon_changes.begin(), m_pending_weapon_changes.end(),
            [client_id](const PendingWeaponChange& e) { return e.id == client_id; }),
        m_pending_weapon_changes.end());
}

void MirrorRegistry::ensure_weapon(u16 client_id, u8 slot, pcstr section, u8 addon_state,
                                   u16 item_id)
{
    if (!g_pGameLevel) return;

    // PLAYER_EQUIPPED names the instance. `bound` is the id we
    // must activate; every no-op / addon-only shortcut below has to agree with
    // it, or a swap between two same-section weapons is silently ignored.
    const bool id_known = (item_id != 0 && item_id != u16(-1));

    CObject* obj = Level().Objects.net_Find(client_id);
    if (!obj) return;
    CInventoryOwner* io = smart_cast<CInventoryOwner*>(obj);
    if (!io) return;

    // Holster: slot 0 = NO_ACTIVE_SLOT. Deactivate; the weapon stays in inventory so a
    // later re-draw just re-activates it (vanilla — no destroy/respawn).
    if (slot == 0)
    {
        io->inventory().Activate(0);
        if (auto it = m_weapons.find(client_id); it != m_weapons.end())
            it->second.slot = 0;
        return;
    }

    if (!section || !section[0]) return;

    auto it = m_weapons.find(client_id);

    // True no-op: same weapon already desired and active.
    if (it != m_weapons.end()
        && it->second.slot == slot
        && it->second.section == section
        && it->second.addon_state == addon_state
        && it->second.item_id != u16(-1)
        && (!id_known || it->second.item_id == item_id))
        return;

    // Addon-only change on the same active weapon (e.g. scope attached): apply in place,
    // no re-activation (avoids replaying the draw animation).
    if (it != m_weapons.end()
        && it->second.slot == slot
        && it->second.section == section
        && it->second.item_id != u16(-1)
        && (!id_known || it->second.item_id == item_id))
    {
        it->second.addon_state = addon_state;
        if (CObject* item_obj = Level().Objects.net_Find(it->second.item_id))
            if (CWeapon* wpn = smart_cast<CWeapon*>(item_obj))
            {
                wpn->SetAddonsState(addon_state);
                wpn->InitAddons();
                wpn->UpdateAddonsVisibility();
                return;
            }
        // item not online → fall through to reconcile/queue
    }

    // Record the desired weapon. Reset the cached item_id on a section change so reconcile
    // re-finds the right item; keep it otherwise (re-draw after a holster).
    const bool section_changed = (it == m_weapons.end()) || (it->second.section != section);
    MirrorWeapon& w = m_weapons[client_id];
    w.section     = section;
    w.slot        = slot;
    w.addon_state = addon_state;
    // A named instance binds directly — find_desired_item then matches that
    // exact object and only falls back to the section if it is not in the
    // inventory (yet). An unnamed one keeps the old reset-on-section-change.
    if (id_known)             w.item_id = item_id;
    else if (section_changed) w.item_id = u16(-1);

    // Arm from an item already in inventory (the snapshot's weapon). No spawn, and the
    // previously-active weapon is LEFT in inventory (vanilla slot switch — never destroyed).
    // If the weapon isn't present yet, queue a pending arm and let the drain wait
    // for the host's inventory snapshot to deliver it.
    if (!reconcile_active_weapon(client_id))
        queue_arm(client_id);
}

void MirrorRegistry::drain_pending_slot_activations()
{
    if (!g_pGameLevel || m_pending_slot_activations.empty()) return;

    auto it = std::remove_if(m_pending_slot_activations.begin(), m_pending_slot_activations.end(),
        [this](PendingSlotActivate& e)
        {
            if (!Level().Objects.net_Find(e.client_id))
                return true;                       // mirror gone

            // Arm from an item already in the NPC's inventory. Succeeds once our
            // weapon is the active item (or holstered).
            if (reconcile_active_weapon(e.client_id))
                return true;

            // Already holding it means reconcile is only waiting on activation
            // (Activate() doesn't make GetActiveSlot() match within the calling
            // frame) — minting then would hand the owner a second copy.
            const bool held = owner_already_holds_desired(e.client_id);

            // Only avatars mint, and only once their gear is known to be absent.
            // An NPC mirror waits here and reports at the deadline instead.
            XrrNetManager* mgr = XrrNetManager::get();
            const bool snapshot_coming = (mgr && mgr->npc_inventory_pending(e.client_id))
                                      || xrr_avatar_gear_pending(e.client_id)
                                      || held;

            if (!e.spawned && mirror_is_avatar(e.client_id) && !snapshot_coming)
            {
                spawn_weapon_entity(e.client_id);
                e.spawned     = true;
                e.deadline_ms = Device.dwTimeGlobal + ACTIVATE_TIMEOUT_MS;
            }
            else if (Device.dwTimeGlobal > e.deadline_ms)
            {
                if (!e.spawned && !held)
                {
                    // Nothing arrived by the deadline — mint, or log the refusal.
                    spawn_weapon_entity(e.client_id);
                    e.spawned     = true;
                    e.deadline_ms = Device.dwTimeGlobal + ACTIVATE_TIMEOUT_MS;
                }
                else
                {
                    // A HELD weapon that never activated falls through to the
                    // diagnostic instead of the last-resort mint — a stuck
                    // activation is an arm failure to report, not a reason to
                    // duplicate the item. in_inv splits the two legs: never
                    // reached m_all (spawn/ownership) vs present but never
                    // activated.
                    pcstr want = "?";
                    if (auto wit = m_weapons.find(e.client_id); wit != m_weapons.end())
                        want = wit->second.section.c_str();
                    int   in_inv   = -1;    // -1 = owner unresolved
                    u32   act_slot = 0;
                    pcstr act_sec  = "";
                    if (CInventoryOwner* io = smart_cast<CInventoryOwner*>(Level().Objects.net_Find(e.client_id)))
                    {
                        in_inv = 0;
                        for (CInventoryItem* item : io->inventory().m_all)
                            if (item && 0 == xr_strcmp(want, item->object().cNameSect().c_str()))
                            {
                                in_inv = 1;
                                break;
                            }
                        act_slot = io->inventory().GetActiveSlot();
                        if (CInventoryItem* act = io->inventory().ActiveItem())
                            act_sec = act->object().cNameSect().c_str();
                    }
                    Msg("![xrRazom][Client] mirror weapon arm timeout: client=%u want=%s in_inv=%d act_slot=%u act=%s",
                        e.client_id, want, in_inv, act_slot, act_sec);
                    return true;
                }
            }
            return false;                          // keep retrying
        });

    m_pending_slot_activations.erase(it, m_pending_slot_activations.end());
}

// ── WEAPON_CHANGE deferral (peer-side) ───────────────────────────────────────
// The change is dispatched the instant it arrives, but the mirror it targets is
// only *queued* by ALIFE_ONLINE_BULK — the mapping lands at
// drain_pending_mirror_spawns, the CObject at the setup pass. Mid level-load the
// change beats both, so it is held on host_id and replayed when the mirror is ready.

void MirrorRegistry::apply_weapon_change(u16 id, u8 slot, pcstr section)
{
    if (resolve_obj(id))
        ensure_weapon(id, slot, section);
    else
        defer_weapon_change(id, slot, section);
}

void MirrorRegistry::defer_weapon_change(u16 id, u8 slot, pcstr section)
{
    // Collapse to latest-per-mirror: a burst of changes while the mirror isn't
    // ready should converge on the host's final weapon, not replay churn.
    for (auto& e : m_pending_weapon_changes)
    {
        if (e.id == id)
        {
            e.slot    = slot;
            e.section = section ? section : "";
            return;
        }
    }
    m_pending_weapon_changes.push_back({ id, slot, section ? section : "" });
}

void MirrorRegistry::drain_pending_weapon_changes()
{
    if (!g_pGameLevel || m_pending_weapon_changes.empty()) return;

    auto it = std::remove_if(m_pending_weapon_changes.begin(), m_pending_weapon_changes.end(),
        [this](PendingWeaponChange& e)
        {
            // Replay only once the mirror is registered AND online, so ensure_weapon's
            // own net_Find succeeds (it can't re-enter this queue — apply paths only
            // defer, and ensure_weapon never touches m_pending_weapon_changes).
            // No timeout: the change is sent once, so the entry waits until the
            // mirror onlines or cancel_pending_arm drops it on a despawn edge.
            if (resolve_obj(e.id))
            {
                ensure_weapon(e.id, e.slot, e.section.c_str());
                return true;
            }
            return false;
        });

    m_pending_weapon_changes.erase(it, m_pending_weapon_changes.end());
}

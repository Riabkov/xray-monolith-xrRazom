#include "stdafx.h"
#include "pch_script.h"
#include "xrr_pending_restore.h"
#include "xrr_player_sync.h"
#include "../sync/xrr_container_sync.h"
#include "../sync/xrr_item_snapshot.h"
#include "../sync/xrr_item_se_data.h"
#include "../core/xrr_buf.h"
#include "../sync/xrr_mirror_map.h"
#include "../sync/xrr_peer_mdata.h"
#include "Actor.h"
#include "Inventory.h"
#include "Weapon.h"
#include "ai_space.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "xrServer_Objects_ALife_Items.h"
#include "xrServer_Objects_ALife_Monsters.h"
#include "actor_defs.h"
#include "script_engine.h"

void XrrPendingRestore::set(xr_vector<PeerInventoryItem>&& inv, u32 money, u8 slot)
{
    m_inventory  = std::move(inv);
    m_money      = money;
    m_equip_slot = slot;
}

void XrrPendingRestore::set_quickslots(const xr_string slots[4])
{
    for (int i = 0; i < 4; ++i)
        m_quickslots[i] = slots[i];
    m_has_quickslots = true;
}

void XrrPendingRestore::set_mdata(xr_vector<u8>&& blob, u64 at)
{
    m_mdata         = std::move(blob);
    m_mdata_at      = at;
    m_mdata_pending = true;
}

void XrrPendingRestore::clear()
{
    m_inventory.clear();
    m_money = 0;
    m_mdata.clear();
    m_mdata_at      = 0;
    m_mdata_pending = false;
    m_equip_slot       = 0;
    m_equip_frames     = 0;
    m_settle_frames    = 0;
    m_holster_frames   = 0;
    m_slot_assignments.clear();
    for (int i = 0; i < 4; ++i)
        m_quickslots[i].clear();
    m_has_quickslots = false;
}

bool XrrPendingRestore::has_pending() const
{
    return !m_inventory.empty() || m_money > 0 || m_has_quickslots || m_mdata_pending
        || m_equip_frames > 0 || m_holster_frames > 0;
}

void XrrPendingRestore::tick(XrrPlayerSyncState& sync_state)
{
    if (m_money > 0 || m_has_quickslots)
        apply_money_and_quickslots();
    if (m_equip_frames > 0 || m_holster_frames > 0)
        try_deferred_equip(sync_state);
}

void XrrPendingRestore::apply_quickslots()
{
    for (int i = 0; i < 4; ++i)
    {
        xr_strcpy(ACTOR_DEFS::g_quick_use_slots[i],
                   sizeof(ACTOR_DEFS::g_quick_use_slots[i]),
                   m_quickslots[i].c_str());
        m_quickslots[i].clear();
    }
    m_has_quickslots = false;
    Msg("[xrRazom] Quickslots restored: [%s] [%s] [%s] [%s]",
        ACTOR_DEFS::g_quick_use_slots[0], ACTOR_DEFS::g_quick_use_slots[1],
        ACTOR_DEFS::g_quick_use_slots[2], ACTOR_DEFS::g_quick_use_slots[3]);
}

static void bake_bundle_entry(CSE_Abstract* se, const PeerInventoryItem& item)
{
    if (CSE_ALifeInventoryItem* ii = se->cast_inventory_item())
    {
        ii->m_fCondition = item.condition;
        for (const auto& upg : item.upgrades)
            ii->add_upgrade(upg.c_str());
    }

    if (CSE_ALifeItemAmmo* ammo_se = se->cast_item_ammo())
        ammo_se->a_elapsed = item.count;
    else if (CSE_ALifeItemWeapon* wpn_se = se->cast_item_weapon())
    {
        wpn_se->a_elapsed = item.ammo_elapsed;
        wpn_se->ammo_type = item.ammo_type;
        wpn_se->m_addon_flags.assign(item.addon_state);
        wpn_se->m_cur_scope = item.scope_index;
        wpn_se->a_elapsed_grenades.unpack_from_byte(item.gl_grenades);
    }
}

// Client-only fields the spawn packet can't carry. 120 s because the drain is
// gated on game_live, a whole level load away. The se blob is not carried: a
// second apply here would land after the mods' first tick.
static void defer_bundle_props(u16 item_id, const PeerInventoryItem& item)
{
    constexpr u32 deadline_ms = 120000;
    XrrItemSnapshot snap;
    snap.section        = item.section;
    snap.condition      = item.condition;
    snap.ammo_count     = item.count;
    snap.ammo_elapsed   = item.ammo_elapsed;
    snap.ammo_type      = item.ammo_type;
    snap.remaining_uses = item.remaining_uses;
    snap.addon_state    = item.addon_state;
    snap.scope_index    = item.scope_index;
    snap.gl_grenades    = item.gl_grenades;
    snap.upgrades.reserve(item.upgrades.size());
    for (const auto& upg : item.upgrades)
        snap.upgrades.emplace_back(upg);
    xrr_defer_item_props(item_id, std::move(snap), u16(-1), deadline_ms);
}

void XrrPendingRestore::apply_mdata()
{
    if (!m_mdata_pending) return;
    m_mdata_pending = false;
    xrr_peer_mdata_apply(ai().script_engine().lua(), m_mdata, m_mdata_at);
    m_mdata.clear();
    m_mdata_at = 0;
}

void XrrPendingRestore::inject_at_world_create()
{
    if (m_inventory.empty())
    {
        apply_mdata();
        return;
    }

    // The actor must still be offline: add_online_impl walks `children` once, so a
    // child added after that never reaches the client inventory.
    CSE_Abstract* se_actor = ai().get_alife() ? ai().get_alife()->objects().object(0, true) : nullptr;
    CSE_ALifeCreatureActor* actor_se = se_actor ? smart_cast<CSE_ALifeCreatureActor*>(se_actor) : nullptr;
    if (!actor_se || actor_se->m_bOnline)
    {
        Msg("![xrRazom] Gear injection: no offline actor entity at world-create — "
            "%u bundle entries dropped", (u32)m_inventory.size());
        m_inventory.clear();
        apply_mdata();
        return;
    }
    CALifeSimulatorBase* alife = const_cast<CALifeSimulator*>(ai().get_alife());

    const Fvector& pos  = actor_se->o_Position;
    const u32      lvid = actor_se->m_tNodeID;
    const auto     gvid = actor_se->m_tGraphID;

    u32 adopted = 0, fallback = 0, riders = 0;
    m_slot_assignments.clear();
    for (const auto& item : m_inventory)
    {
        // A failed adoption still restores the item, just under an unshared id.
        const u16 want = xrr_adopt_host_id(item.peer_item_id, item.section.c_str());
        if (want == u16(-1)) ++fallback;

        // Asserts on an unknown section; the HELLO config fingerprint keeps the
        // peer's item set equal to the host's.
        CSE_Abstract* se = alife->spawn_item(item.section.c_str(), pos, lvid, gvid,
                                             actor_se->ID, true, want);
        bake_bundle_entry(se, item);
        if (!item.se_data_blob.empty())
        {
            XrrReader rd(item.se_data_blob.data(), item.se_data_blob.size());
            xrr_read_item_se_data(rd, se->ID);
            ++riders;
        }
        defer_bundle_props(se->ID, item);
        ++adopted;

        if (item.place == 1 || item.place == 2) // eItemPlaceSlot / eItemPlaceBelt
            m_slot_assignments.push_back({item.section, item.slot, item.place});
    }

    Msg("[xrRazom] Gear injected at world-create: %u of %u bundle entries as actor children "
        "(%u id fallback(s), %u se blobs restored) — actor comes online carrying them; "
        "%u slot/belt assignments for the deferred equip",
        adopted, (u32)m_inventory.size(), fallback, riders, (u32)m_slot_assignments.size());
    m_inventory.clear();
    // Vanilla order: load_state fires only after every entity (and its se blob)
    // exists, so mods alias populated tables instead of minting fresh ones.
    apply_mdata();
    // CInventory::Take puts each item into its free base slot as it comes online;
    // the equip pass re-places them to the record once the actor is live.
    m_equip_frames = 3;
}

void XrrPendingRestore::apply_money_and_quickslots()
{
    CActor* actor = Actor();
    if (!actor || !actor->g_Alive()) return;

    if (m_money > 0)
    {
        actor->set_money(m_money, false);
        Msg("[xrRazom] Gear restore: set money to %u", m_money);
        m_money = 0;
    }
    if (m_has_quickslots)
        apply_quickslots();
}

void XrrPendingRestore::try_deferred_equip(XrrPlayerSyncState& sync_state)
{
    // Persistent weapon un-slot window
    if (m_holster_frames > 0)
    {
        --m_holster_frames;
        CActor* actor = Actor();
        if (actor && actor->g_Alive() && !m_slot_assignments.empty())
        {
            CInventory& inv = actor->inventory();
            for (u16 s = KNIFE_SLOT; s <= inv.LastSlot(); ++s)
            {
                bool has_assignment = false;
                for (const auto& a : m_slot_assignments)
                    if (a.place == 1 && a.slot == s) { has_assignment = true; break; }
                if (has_assignment) continue;

                PIItem si = inv.ItemFromSlot(s);
                if (!si) continue;
                if (smart_cast<CWeapon*>(&si->object()))
                {
                    inv.Ruck(si);
                    Msg("[xrRazom] Holster window: moved %s from slot %u to ruck",
                        si->object().cNameSect().c_str(), s);
                }
            }
        }
        if (m_holster_frames == 0)
        {
            m_slot_assignments.clear();
            m_equip_slot = 0;
            // The host rekeys its PeerDb with this world's peer-side ids.
            sync_state.inv_force_send = true;
            // The equip poll was suppressed for the whole restore.
            sync_state.equipped_force_send = true;
        }
    }

    // One-shot equip pass
    if (m_equip_frames <= 0) return;
    if (--m_equip_frames > 0) return;

    CActor* actor = Actor();
    if (!actor || !actor->g_Alive()) return;

    // No assignments is a placement data gap, not "everything in the ruck": keep
    // the engine's auto-equip, but still run the holster window for the rekey.
    if (m_slot_assignments.empty())
    {
        Msg("[xrRazom] Deferred equip: no slot/belt assignments — placement left as-is");
        m_holster_frames = 15;
        return;
    }

    CInventory& inv = actor->inventory();

    // Nothing may be active or mid-switch: Activate() reads an active slot as a
    // shown item, so a target re-slotted mid-hide ends hidden with the slot
    // still marked active.
    if (inv.GetActiveSlot() != NO_ACTIVE_SLOT || inv.GetNextActiveSlot() != NO_ACTIVE_SLOT)
    {
        if (inv.GetNextActiveSlot() != NO_ACTIVE_SLOT)
            inv.Activate(NO_ACTIVE_SLOT);
        if (++m_settle_frames < 120)
        {
            m_equip_frames = 1;
            return;
        }
        Msg("![xrRazom] Deferred equip: active slot never cleared (%u frames) — proceeding",
            (u32)m_settle_frames);
    }
    m_settle_frames = 0;

    u32 cleared = 0;
    for (u16 s = KNIFE_SLOT; s <= inv.LastSlot(); ++s)
    {
        PIItem si = inv.ItemFromSlot(s);
        if (!si) continue;
        bool keep = false;
        for (const auto& a : m_slot_assignments)
            if (a.place == 1 && a.slot == s && a.section == si->object().cNameSect().c_str())
            { keep = true; break; }
        if (keep) continue;
        inv.Ruck(si);
        ++cleared;
    }

    // Slots before the belt: the bare actor has zero artifact-belt slots, the
    // outfit unlocks them.
    u32 slotted = 0, belted = 0;
    for (const auto& a : m_slot_assignments)
    {
        if (a.place != 1) continue;
        for (PIItem pi : inv.m_all)
        {
            if (!pi) continue;
            if (a.section != pi->object().cNameSect().c_str()) continue;
            if (pi->CurrPlace() == eItemPlaceSlot) continue;
            if (inv.Slot(a.slot, pi, true))
            {
                ++slotted;
                Msg("[xrRazom] Deferred equip: slotted %s → slot %u", a.section.c_str(), a.slot);
            }
            break;
        }
    }

    for (const auto& a : m_slot_assignments)
    {
        if (a.place != 2) continue;
        for (PIItem pi : inv.m_all)
        {
            if (!pi) continue;
            if (a.section != pi->object().cNameSect().c_str()) continue;
            if (pi->CurrPlace() == eItemPlaceBelt) continue;
            if (inv.Belt(pi))
            {
                ++belted;
                Msg("[xrRazom] Deferred equip: belted %s", a.section.c_str());
            }
            break;
        }
    }

    // The active slot last, through the engine's own switch: nothing is active by
    // now, so Activate() queues it and Update shows it.
    for (const auto& a : m_slot_assignments)
        if (a.place == 1 && a.slot == m_equip_slot)
        {
            inv.Activate(m_equip_slot);
            break;
        }

    m_holster_frames = 15;

    Msg("[xrRazom] Deferred equip: cleared %u slots, slotted %u, belted %u (active_slot=%u, assignments=%u)",
        cleared, slotted, belted, m_equip_slot, (u32)m_slot_assignments.size());
}

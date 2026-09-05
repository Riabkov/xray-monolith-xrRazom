#include "stdafx.h"
#include "pch_script.h"
#include "xrr_item_snapshot.h"
#include "xrr_item_se_data.h"
#include "../core/xrr_buf.h"
#include "Inventory_item.h"
#include "WeaponAmmo.h"
#include "Weapon.h"
#include "WeaponMagazined.h"
#include "WeaponMagazinedWGrenade.h"
#include "eatable_item.h"
#include "GameObject.h"
#include "ai_space.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "inventory_upgrade_manager.h"
#include "xrServer_Objects_ALife_Items.h"

// Fetch the server CSE for an item id as a CSE_ALifeInventoryItem, or nullptr.
// The CSE — not the online client object — is what STATE_Write serializes on
// save and what carries across a transition, so it owns upgrade persistence.
static CSE_ALifeInventoryItem* xrr_cse_inventory_item(u16 id)
{
    const CALifeSimulator* alife = ai().get_alife();
    if (!alife) return nullptr;
    CSE_Abstract* abs = alife->objects().object(id, true);
    return abs ? abs->cast_inventory_item() : nullptr;
}

void XrrItemSnapshot::write(XrrWriter& w) const
{
    w.w_u16(item_id);
    w.w_str(section.c_str());
    w.w_f32(condition);
    w.w_u16(ammo_count);
    w.w_u16(ammo_elapsed);
    w.w_u8(ammo_type);
    w.w_u8(remaining_uses);
    w.w_u8(addon_state);
    w.w_u8(gl_grenades);
    const u8 upg_count = upgrades.size() < 255
        ? static_cast<u8>(upgrades.size())
        : u8(255);
    w.w_u8(upg_count);
    for (u8 i = 0; i < upg_count; ++i)
        w.w_str(upgrades[i].c_str());

    // Opaque per-item se_object blob — flag-gated so non-Lua items cost 1 byte.
    xrr_write_se_blob_field(w, se_data_blob);
}

bool XrrItemSnapshot::read(XrrReader& r)
{
    item_id = r.r_u16();
    XrrStrView sec = r.r_str();
    if (!r.good()) return false;
    section.assign(sec.ptr, sec.len);

    condition      = r.r_f32();
    ammo_count     = r.r_u16();
    ammo_elapsed   = r.r_u16();
    ammo_type      = r.r_u8();
    remaining_uses = r.r_u8();
    addon_state    = r.r_u8();
    gl_grenades    = r.r_u8();
    const u8 upg_count = r.r_u8();
    if (!r.good()) return false;

    upgrades.clear();
    upgrades.reserve(upg_count);
    for (u8 i = 0; i < upg_count; ++i)
    {
        XrrStrView upg = r.r_str();
        if (!r.good()) return false;
        upgrades.emplace_back(upg.ptr, upg.len);
    }

    if (!xrr_read_se_blob_field(r, se_data_blob)) return false;
    return true;
}

XrrItemSnapshot XrrItemSnapshot::from_item(CInventoryItem* itm, bool with_se_data)
{
    XrrItemSnapshot s;
    if (!itm) return s;

    CGameObject& go = itm->object();
    s.section   = go.cNameSect().c_str();
    s.condition = itm->GetCondition();

    // Shared id (§2): our own object id IS the shared id, on host and peer
    // alike (peer mirrors/host-minted items adopt the host's id at spawn).
    s.item_id = static_cast<u16>(go.ID());

    if (CWeaponAmmo* ammo = smart_cast<CWeaponAmmo*>(&go))
        s.ammo_count = ammo->m_boxCurr;

    if (CWeaponMagazined* mag = smart_cast<CWeaponMagazined*>(&go))
    {
        s.ammo_elapsed = static_cast<u16>(mag->GetAmmoElapsed());
        s.ammo_type    = mag->GetAmmoType();   // selected/loaded ammo index
    }

    // Underbarrel GL weapons: PerformSwitchGL swaps the primary and GL magazines
    // in grenade mode, so the GetAmmoElapsed/GetAmmoType read above is the GL
    // magazine (not the primary) while in GL mode. Re-read both magazines
    // mode-independently — fixes the primary capture AND records the GL grenade.
    if (CWeaponMagazinedWGrenade* glw = smart_cast<CWeaponMagazinedWGrenade*>(&go))
    {
        u16 prim_count; u8 prim_type, gl_count, gl_type;
        glw->GetCanonicalMagazines(prim_count, prim_type, gl_count, gl_type);
        s.ammo_elapsed = prim_count;
        s.ammo_type    = prim_type;
        s.gl_grenades  = static_cast<u8>(((gl_type & 0x3) << 6) | (gl_count & 0x3F));
    }

    if (CEatableItem* eat = itm->cast_eatable_item())
        s.remaining_uses = eat->GetRemainingUses();

    if (CWeapon* wpn = smart_cast<CWeapon*>(&go))
        s.addon_state = wpn->GetAddonsState();

    const CInventoryItem::Upgrades_type& upgs = itm->upgardes();
    s.upgrades.reserve(upgs.size());
    for (size_t i = 0; i < upgs.size(); ++i)
        s.upgrades.emplace_back(upgs[i].c_str());

    // Capture the per-item Lua se_object blob (parts/PDA-info/disguise/…) now —
    // serialization needs a lua_State, which write() doesn't have.
    if (with_se_data)
        s.se_data_blob = xrr_capture_item_se_blob(static_cast<u16>(go.ID()));

    return s;
}

void XrrItemSnapshot::apply_to(CInventoryItem* itm) const
{
    if (!itm) return;

    CGameObject& go = itm->object();

    if (itm->GetCondition() != condition)
        itm->SetCondition(condition);

    if (ammo_count > 0)
    {
        if (CWeaponAmmo* ammo = smart_cast<CWeaponAmmo*>(&go))
        {
            if (ammo->m_boxCurr != ammo_count)
                ammo->m_boxCurr = ammo_count;
        }
    }

    if (CWeaponMagazined* mag = smart_cast<CWeaponMagazined*>(&go))
    {
        // Set the loaded ammo type before (re)filling the magazine — SetAmmoElapsed
        // fills m_magazine with m_ammoTypes[m_ammoType] (Weapon.cpp:2961), so the
        // type must be current first. On a type change with an unchanged round
        // count, SetAmmoElapsed alone would keep the old-type cartridges (it only
        // rebuilds on a size mismatch), so drop the magazine to force a refill.
        // Guard the index — SetAmmoElapsed dereferences m_ammoTypes[m_ammoType]
        // unchecked (Weapon.cpp:2961), and SetAmmoType bypasses the validation the
        // engine's own net_Import does. A same-build host never sends an OOB index,
        // but never trust the wire with an array subscript.
        const bool type_valid   = (ammo_type < mag->m_ammoTypes.size());
        const bool type_changed = type_valid && (mag->GetAmmoType() != ammo_type);
        if (type_changed)
        {
            mag->SetAmmoElapsed(0);
            mag->SetAmmoType(ammo_type);
        }
        if (static_cast<u16>(mag->GetAmmoElapsed()) != ammo_elapsed)
            mag->SetAmmoElapsed(static_cast<int>(ammo_elapsed));
    }

    // Underbarrel GL grenade. The CSE carries it via a_elapsed_grenades, but
    // net_Spawn's single-player branch sets iAmmoElapsed2 from it WITHOUT filling
    // m_magazine2 (only the non-SP branch pushes a cartridge), leaving a half-loaded
    // GL that can't fire and reads as empty. Reconcile here via SetAmmoElapsed2,
    // which rebuilds m_magazine2 to match. Gate on the cartridge VECTOR (not the
    // count — net_Spawn already set the count) and on NORMAL mode: PerformSwitchGL's
    // swap makes m_magazine2 the PRIMARY magazine in grenade mode, so SetAmmoElapsed2
    // would corrupt it (a freshly-restored weapon is always in normal mode). gl_count
    // == 0 (no GL / empty) is left alone so we never clear a GL we didn't capture.
    if (CWeaponMagazinedWGrenade* glw = smart_cast<CWeaponMagazinedWGrenade*>(&go))
    {
        const u8 gl_count = gl_grenades & 0x3F;
        const u8 gl_type  = gl_grenades >> 6;
        if (gl_count > 0 && !glw->GetGrenadeLauncherMode()
            && gl_type < glw->m_ammoTypes2.size()
            && static_cast<u8>(glw->m_magazine2.size()) != gl_count)
        {
            glw->SetAmmoType2(gl_type);
            glw->SetAmmoElapsed2(gl_count);
        }
    }

    if (remaining_uses > 0)
    {
        if (CEatableItem* eat = itm->cast_eatable_item())
        {
            if (eat->GetRemainingUses() != remaining_uses)
                eat->SetRemainingUses(remaining_uses);
        }
    }

    // Only re-init addons when the bitfield actually changes. Calling
    // InitAddons() unconditionally races the physics worker thread — geoms
    // for the kept item can be re-registered while ODE is iterating, leaving
    // dxGeomUserData::ph_ref_object pointing at freed memory and crashing
    // the next contact-mark callback. The vanilla engine never re-calls
    // InitAddons() outside of Weapon::Load + actual addon changes.
    if (CWeapon* wpn = smart_cast<CWeapon*>(&go))
    {
        if (wpn->GetAddonsState() != addon_state)
        {
            wpn->SetAddonsState(addon_state);
            wpn->InitAddons();
        }
    }

    if (!upgrades.empty() && ai().get_alife())
    {
        auto& umgr = ai().alife().inventory_upgrade_manager();
        for (const xr_string& upg_str : upgrades)
        {
            shared_str upg(upg_str.c_str());
            if (!itm->has_upgrade(upg))
                umgr.upgrade_install(*itm, upg, true);
        }

        // upgrade_install(loading=true) only touches the CLIENT CInventoryItem —
        // it skips the GE_INSTALL_UPGRADE event that normally also records the
        // upgrade on the server CSE (CSE_ALifeInventoryItem::m_upgrades). But the
        // CSE is the only thing serialized on save / carried across a transition
        // (STATE_Write), so without this the item visibly keeps its upgrades at
        // runtime yet loses them on the next save-load / level change. Mirror the
        // client's final upgrade list onto the CSE so persistence matches what
        // the player sees.
        if (CSE_ALifeInventoryItem* ii = xrr_cse_inventory_item(static_cast<u16>(go.ID())))
        {
            const CInventoryItem::Upgrades_type& cur = itm->upgardes();
            ii->m_upgrades.clear();
            ii->m_upgrades.reserve(cur.size());
            for (const shared_str& u : cur)
                ii->m_upgrades.push_back(u);
        }
    }
}

void XrrItemSnapshot::apply_se_data_to_cse(u16 item_id) const
{
    if (se_data_blob.empty()) return;
    XrrReader rd(se_data_blob.data(), se_data_blob.size());
    xrr_read_item_se_data(rd, item_id);
}

PeerInventoryItem xrr_peer_item_from_snapshot(u32 peer_item_id,
                                             const XrrItemSnapshot& snap,
                                             u8 slot, u8 place)
{
    PeerInventoryItem it;
    it.peer_item_id   = peer_item_id;
    it.section        = snap.section;
    it.condition      = snap.condition;
    it.count          = snap.ammo_count;       // CWeaponAmmo box stack
    it.ammo_elapsed   = snap.ammo_elapsed;     // CWeaponMagazined mag
    it.ammo_type      = snap.ammo_type;        // loaded ammo index
    it.gl_grenades    = snap.gl_grenades;      // underbarrel GL packed byte
    it.addon_state    = snap.addon_state;
    it.remaining_uses = snap.remaining_uses;
    it.upgrades       = snap.upgrades;
    it.se_data_blob   = snap.se_data_blob;     // per-item Lua se_object data
    it.slot           = slot;
    it.place          = place;
    return it;
}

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
#include "xrServer.h"
#include "xrMessages.h"
#include "xrServer_Objects_ALife_Items.h"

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
    w.w_u8(scope_index);
    w.w_u8(gl_grenades);
    const u8 upg_count = upgrades.size() < 255
        ? static_cast<u8>(upgrades.size())
        : u8(255);
    w.w_u8(upg_count);
    for (u8 i = 0; i < upg_count; ++i)
        w.w_str(upgrades[i].c_str());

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
    scope_index    = r.r_u8();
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

    s.item_id = static_cast<u16>(go.ID());

    if (CWeaponAmmo* ammo = smart_cast<CWeaponAmmo*>(&go))
        s.ammo_count = ammo->m_boxCurr;

    if (CWeaponMagazined* mag = smart_cast<CWeaponMagazined*>(&go))
    {
        s.ammo_elapsed = static_cast<u16>(mag->GetAmmoElapsed());
        s.ammo_type    = mag->GetAmmoType();
    }

    // PerformSwitchGL swaps the primary and GL magazines in grenade mode, so the read
    // above may be the GL's; re-read both mode-independently.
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
    {
        s.addon_state = wpn->GetAddonsState();
        s.scope_index = wpn->m_cur_scope;
    }

    const CInventoryItem::Upgrades_type& upgs = itm->upgardes();
    s.upgrades.reserve(upgs.size());
    for (size_t i = 0; i < upgs.size(); ++i)
        s.upgrades.emplace_back(upgs[i].c_str());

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
        // SetAmmoElapsed fills from m_ammoTypes[m_ammoType] unchecked and rebuilds only
        // on a size change, so a type change empties the magazine first and the wire
        // index is bounds-checked.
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

    // net_Spawn's single-player branch sets iAmmoElapsed2 without filling m_magazine2,
    // so the GL can't fire; gate on the vector, not the count. Normal mode only: in
    // grenade mode m_magazine2 is the primary.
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

    // InitAddons only on a real change: it re-registers geoms while the physics
    // worker iterates, leaving a dangling ph_ref_object.
    if (CWeapon* wpn = smart_cast<CWeapon*>(&go))
    {
        // An index past m_scopes keeps the local one. On a modular weapon, 0 under a
        // set scope bit is unknown and net_Spawn's roll stands.
        const bool scope_bit = (addon_state & CSE_ALifeItemWeapon::eWeaponAddonScope) != 0;
        const bool unknown   = wpn->m_modular_attachments && scope_bit && scope_index == 0;
        const bool index_changed = !unknown
                                && scope_index < wpn->m_scopes.size()
                                && wpn->m_cur_scope != scope_index;
        if (wpn->GetAddonsState() != addon_state || index_changed)
        {
            // Vanilla Attach's order: LoadScopeKoeffs no-ops on a modular weapon until
            // the scope bit is set, and InitAddons reads the optic by index.
            if (index_changed)
                wpn->set_cur_scope(scope_index);
            wpn->SetAddonsState(addon_state);
            if (index_changed)
                if (CWeaponMagazined* mag = smart_cast<CWeaponMagazined*>(wpn))
                    mag->LoadScopeKoeffs();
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

        // upgrade_install(loading=true) skips GE_INSTALL_UPGRADE, so the CSE, the only
        // thing save and transitions serialize, would never learn the upgrades.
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
                                             XrrItemSnapshot snap,
                                             u8 slot, u8 place)
{
    PeerInventoryItem it;
    it.peer_item_id   = peer_item_id;
    it.section        = std::move(snap.section);
    it.condition      = snap.condition;
    it.count          = snap.ammo_count;
    it.ammo_elapsed   = snap.ammo_elapsed;
    it.ammo_type      = snap.ammo_type;
    it.gl_grenades    = snap.gl_grenades;
    it.addon_state    = snap.addon_state;
    it.scope_index    = snap.scope_index;
    it.remaining_uses = snap.remaining_uses;
    it.upgrades       = std::move(snap.upgrades);
    it.se_data_blob   = std::move(snap.se_data_blob);
    it.slot           = slot;
    it.place          = place;
    return it;
}

// PeerInventoryItem wire form: writer and reader adjacent, to be read as a diff.

void PeerInventoryItem::write_entry(XrrWriter& w) const
{
    w.w_u32(peer_item_id);
    w.w_str(section.c_str());
    w.w_u16(count);
    w.w_f32(condition);
    w.w_u16(ammo_elapsed);
    w.w_u8(ammo_type);
    w.w_u8(gl_grenades);
    w.w_u8(addon_state);
    w.w_u8(scope_index);
    w.w_u8(slot);
    w.w_u8(place);
    w.w_u8(remaining_uses);
    const u8 upg_count = upgrades.size() < 255 ? static_cast<u8>(upgrades.size()) : u8(255);
    w.w_u8(upg_count);
    for (u8 i = 0; i < upg_count; ++i)
        w.w_str(upgrades[i].c_str());
    xrr_write_se_blob_field(w, se_data_blob);
}

bool PeerInventoryItem::read_entry(XrrReader& rd)
{
    peer_item_id = rd.r_u32();
    XrrStrView sec = rd.r_str();   section.assign(sec.ptr, sec.len);
    count          = rd.r_u16();
    condition      = rd.r_f32();
    ammo_elapsed   = rd.r_u16();
    ammo_type      = rd.r_u8();
    gl_grenades    = rd.r_u8();
    addon_state    = rd.r_u8();
    scope_index    = rd.r_u8();
    slot           = rd.r_u8();
    place          = rd.r_u8();
    remaining_uses = rd.r_u8();
    // A truncated entry must not spin a 255-iteration loop over an exhausted reader.
    const u8 upg_count = rd.good() ? rd.r_u8() : u8(0);
    upgrades.clear();
    upgrades.reserve(upg_count);
    for (u8 i = 0; i < upg_count; ++i)
    {
        XrrStrView sv = rd.r_str();
        // An overrun r_str yields an empty name, which would reach upgrade_install.
        if (!rd.good()) break;
        upgrades.emplace_back(sv.ptr, sv.len);
    }
    xrr_read_se_blob_field(rd, se_data_blob);
    return rd.good();
}

// Baked, because a post-online correction is too late: item_parts rolls read the
// brief full-condition default, and set_condition on a fresh object is unreliable.
CSE_Abstract* xrr_spawn_item_with_snapshot(CALifeSimulator* alife,
                                           const XrrItemSnapshot& snap,
                                           const Fvector& pos, u32 lvid, u16 gvid,
                                           u16 parent_id,
                                           u16 xrr_requested_id)
{
    if (!alife) return nullptr;

    auto bake = [&](CSE_Abstract* se)
    {
        if (!se) return;
        if (snap.section_defaults)
        {
            // Pre-filling a magazine would mint rounds the host's alife_create never had.
            return;
        }
        if (CSE_ALifeInventoryItem* ii = se->cast_inventory_item())
        {
            ii->m_fCondition = snap.condition;
            // Baked so net_Spawn_install_upgrades and an early save both keep them.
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
            wpn->m_cur_scope = snap.scope_index;
            // gl_grenades is not baked: net_Spawn sets iAmmoElapsed2 but never fills
            // m_magazine2, which the capture reads. The deferred apply_to sets it.
        }
    };

    CSE_ALifeDynamicObject* parent = (parent_id != ALife::_OBJECT_ID(-1))
        ? ai().alife().objects().object(parent_id, true)
        : nullptr;

    // Nothing is materialising now: net_Spawn reads the CSE fields when it does.
    if (parent_id == ALife::_OBJECT_ID(-1) || !parent || !parent->m_bOnline)
    {
        CSE_Abstract* se = alife->spawn_item(snap.section.c_str(), pos, lvid, gvid, parent_id,
                                             true, xrr_requested_id);
        bake(se);
        return se;
    }

    // Online parent: its net_Spawn runs now, so the fields must ride the packet.
    NET_Packet packet;
    packet.w_begin(M_SPAWN);
    packet.w_stringZ(snap.section.c_str());

    // Built at the requested id, never fresh-then-overwritten: that leaks an id and
    // bakes the wrong one into the name. Unregistered, so FreeID alone releases it.
    CSE_Abstract* tmp = alife->spawn_item(snap.section.c_str(), pos, lvid, gvid, parent_id,
                                          false, xrr_requested_id);
    if (!tmp) return nullptr;
    bake(tmp);
    const u16 tmp_id = tmp->ID;
    tmp->Spawn_Write(packet, FALSE);
    alife->server().FreeID(tmp_id, 0);
    F_entity_Destroy(tmp);

    ClientID clientID;
    clientID.set(0xffff);
    u16 dummy;
    packet.r_begin(dummy);
    VERIFY(dummy == M_SPAWN);
    return alife->server().Process_spawn(packet, clientID);
}

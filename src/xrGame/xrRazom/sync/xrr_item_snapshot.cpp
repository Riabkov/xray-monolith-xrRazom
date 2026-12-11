#include "stdafx.h"
#include "pch_script.h"
#include "xrr_item_snapshot.h"
#include "xrr_item_se_data.h"
#include "xrr_world_rows.h"
#include "xrr_entity_release.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_lifetime.h"
#include "../core/xrr_engine_bridge.h"
#include "Inventory_item.h"
#include "attachment_owner.h"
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

xr_vector<u8> xrr_instance_record_bytes(const CSE_InstanceRecord& record)
{
    if (record.empty()) return {};
    NET_Packet packet;
    packet.write_start();
    record.write(packet);
    xr_vector<u8> bytes;
    bytes.assign(packet.B.data, packet.B.data + packet.B.count);
    return bytes;
}

void xrr_instance_record_from_bytes(const xr_vector<u8>& bytes, CSE_InstanceRecord& record)
{
    if (bytes.empty())
    {
        record.clear();
        return;
    }
    NET_Packet packet;
    packet.construct(bytes.data(), u32(bytes.size()));
    packet.r_pos = 0;
    record.read(packet);
}

// Tested against the owner's list, not enabled(): enable(true) latches even when the
// owner refuses the attach. A latched item is attached directly, since a CTorch's
// enable(false) would also switch its light off.
void xrr_apply_mirror_item_attached(CInventoryItem* itm, bool attached)
{
    if (!xrr_is_peer_session()) return;

    CObject* parent = itm->object().H_Parent();
    CAttachmentOwner* owner = parent ? smart_cast<CAttachmentOwner*>(parent) : nullptr;
    if (!owner) return;
    // Not an avatar: its attachments follow its slots (reconcile_worn_gear).
    if (!xrr_is_npc_mirror(parent) || !xrr_peer_world_live(parent->cast_entity())) return;
    if (owner->attached(itm) == attached) return;

    if (attached && itm->enabled())
        owner->attach(itm);
    else if (attached || itm->enabled())
        itm->enable(attached);
    else
        owner->detach(itm);
}

namespace
{
    // The ini list CWeapon::Load builds m_scopes from. Entries install_upgrade_addon appends are
    // missing here, so for them the index stands.
    pcstr config_scope_entries(pcstr weapon_section)
    {
        if (!pSettings->section_exist(weapon_section)
            || READ_IF_EXISTS(pSettings, r_s32, weapon_section, "scope_status", 0) != ALife::eAddonAttachable)
            return nullptr;
        if (!READ_IF_EXISTS(pSettings, r_bool, weapon_section, "modular_attachments", false))
            return READ_IF_EXISTS(pSettings, r_string, weapon_section, "scopes_sect", weapon_section);
        pcstr group = READ_IF_EXISTS(pSettings, r_string, weapon_section, "modular_scope_group", nullptr);
        return group ? READ_IF_EXISTS(pSettings, r_string, group, "scopes", nullptr) : nullptr;
    }

    xr_vector<shared_str> config_scope_list(pcstr weapon_section)
    {
        xr_vector<shared_str> list;
        pcstr entries = config_scope_entries(weapon_section);
        if (!entries) return list;
        for (int i = 0, count = _GetItemCount(entries); i < count; ++i)
        {
            string128 entry;
            _GetItem(entries, i, entry);
            list.emplace_back(entry);
        }
        return list;
    }

    xr_string scope_section_at(const xr_vector<shared_str>& list, bool modular, u8 addon_flags, u8 index)
    {
        if (!(addon_flags & CSE_ALifeItemWeapon::eWeaponAddonScope) || index >= list.size() || (modular && index == 0))
            return {};
        return list[index].c_str();
    }

    // Leaves `index` alone when the list lacks the section.
    bool find_scope_index(const xr_vector<shared_str>& list, const xr_string& section, u8& index)
    {
        for (size_t i = 0; i < list.size() && i <= 0xFF; ++i)
            if (list[i].size() && 0 == xr_strcmp(list[i].c_str(), section.c_str()))
            {
                index = u8(i);
                return true;
            }
        return false;
    }

    // A modular group's entry 0 is a placeholder, never an optic (the zero rule), so it names nothing.
    bool stated_scope_index(const xr_vector<shared_str>& list, bool modular, const xr_string& section, u8& index)
    {
        u8 found = 0;
        if (!find_scope_index(list, section, found) || (modular && found == 0)) return false;
        index = found;
        return true;
    }

    bool record_is_modular(const CSE_ALifeItemWeapon* record)
    {
        return READ_IF_EXISTS(pSettings, r_bool, record->s_name.c_str(), "modular_attachments", false);
    }

    // On a modular weapon install_upgrade_addon rebuilds the list from the upgrade's group,
    // so the config's positions may be wrong there; no list leaves the index unnamed.
    xr_vector<shared_str> record_scope_list(const CSE_ALifeItemWeapon* record)
    {
        if (!record->m_upgrades.empty() && record_is_modular(record)) return {};
        return config_scope_list(record->s_name.c_str());
    }

    struct PendingScope
    {
        shared_str item_section;   // a recycled id under another section drops the entry
        xr_string  section;
    };
    // Per world: a host's records on other levels come online after its next transition.
    struct PendingScopesWorldState
    {
        xr_unordered_map<u16, PendingScope> entries;
    };
    XrrPerWorld<PendingScopesWorldState> s_pending_scopes;

    // In vanilla Attach's order: LoadScopeKoeffs no-ops on a modular weapon until the scope bit
    // is set, and InitAddons reads the optic by index. InitAddons only on a real change: it
    // re-registers geoms while the physics worker iterates, leaving a dangling ph_ref_object.
    void apply_weapon_addons(CWeapon* wpn, u8 addon_state, u8 index, const xr_string& section)
    {
        // An index past m_scopes keeps the local one. On a modular weapon, 0 under a set
        // scope bit is unknown and net_Spawn's roll stands.
        u8 scope = index;
        find_scope_index(wpn->m_scopes, section, scope);
        const bool scope_bit = (addon_state & CSE_ALifeItemWeapon::eWeaponAddonScope) != 0;
        const bool unknown   = wpn->m_modular_attachments && scope_bit && scope == 0;
        const bool index_changed = !unknown && scope < wpn->m_scopes.size() && wpn->m_cur_scope != scope;
        if (wpn->GetAddonsState() != addon_state || index_changed)
        {
            if (index_changed)
                wpn->set_cur_scope(scope);
            wpn->SetAddonsState(addon_state);
            if (index_changed)
                if (CWeaponMagazined* mag = smart_cast<CWeaponMagazined*>(wpn))
                    mag->LoadScopeKoeffs();
            wpn->UpdateAddonsVisibility();
            wpn->InitAddons();
        }
        s_pending_scopes->entries.erase(u16(wpn->ID()));
        // A record bake may have left the sender's index there.
        wpn->sync_cur_scope_to_server();
    }
}

void xrr_write_scope_section(XrrWriter& writer, const xr_string& section)
{
    // A u8 length, so no scope costs one byte. Load reads each entry into a string128.
    const u8 len = section.size() < 128 ? u8(section.size()) : u8(0);
    writer.w_u8(len);
    writer.w_raw(section.data(), len);
}

void xrr_read_scope_section(XrrReader& rd, xr_string& section)
{
    const u8 len = rd.r_u8();
    section.resize(len);
    if (len) rd.r_raw(&section[0], len);
    if (!rd.good()) section.clear();
}

void xrr_write_scope(XrrWriter& writer, u8 index, const xr_string& section)
{
    writer.w_u8(index);
    xrr_write_scope_section(writer, section);
}

void xrr_read_scope(XrrReader& rd, u8& index, xr_string& section)
{
    index = rd.r_u8();
    xrr_read_scope_section(rd, section);
}

xr_string xrr_scope_section(const CWeapon* wpn)
{
    return scope_section_at(wpn->m_scopes, wpn->m_modular_attachments, wpn->GetAddonsState(), wpn->m_cur_scope);
}

xr_string xrr_scope_section(const CSE_ALifeItemWeapon* record)
{
    const u8 flags = u8(record->m_addon_flags.get());
    if (!(flags & CSE_ALifeItemWeapon::eWeaponAddonScope)) return {};
    // The record's index may be the sender's, where no list was known to resolve it.
    const auto waiting = s_pending_scopes->entries.find(u16(record->ID));
    if (waiting != s_pending_scopes->entries.end() && waiting->second.item_section == record->s_name)
        return waiting->second.section;
    // One entry, not record_scope_list: a join build names every scoped weapon record.
    if (record_is_modular(record) && (record->m_cur_scope == 0 || !record->m_upgrades.empty())) return {};
    pcstr entries = config_scope_entries(record->s_name.c_str());
    if (!entries || record->m_cur_scope >= _GetItemCount(entries)) return {};
    string128 entry;
    return _GetItem(entries, record->m_cur_scope, entry);
}

void xrr_queue_scope_section(CSE_Abstract* se, const xr_string& section)
{
    CSE_ALifeItemWeapon* record = se ? se->cast_item_weapon() : nullptr;
    if (!record) return;
    const u16 id = u16(se->ID);
    if (section.empty())
    {
        s_pending_scopes->entries.erase(id);
        return;
    }
    if (CWeapon* wpn = smart_cast<CWeapon*>(xrr_live_object(id)))
    {
        apply_weapon_addons(wpn, wpn->GetAddonsState(), wpn->m_cur_scope, section);
        return;
    }
    // For a save taken before the online; the entry stays, as net_Spawn's list may differ.
    stated_scope_index(record_scope_list(record), record_is_modular(record), section, record->m_cur_scope);
    s_pending_scopes->entries[id] = { se->s_name, section };
}

bool xrr_take_pending_scope(CWeapon* wpn, u8& index)
{
    auto& entries = s_pending_scopes->entries;
    const auto waiting = entries.find(u16(wpn->ID()));
    if (waiting == entries.end()) return false;
    const bool found = waiting->second.item_section == wpn->cNameSect()
                    && stated_scope_index(wpn->m_scopes, wpn->m_modular_attachments, waiting->second.section, index);
    entries.erase(waiting);
    return found;
}

void xrr_forget_pending_scope(u16 id)
{
    s_pending_scopes->entries.erase(id);
}

void XrrItemSnapshot::write(XrrWriter& writer) const
{
    writer.w_u16(item_id);
    writer.w_str(section.c_str());
    writer.w_f32(condition);
    writer.w_u16(ammo_count);
    writer.w_u16(ammo_elapsed);
    writer.w_u8(ammo_type);
    writer.w_u8(remaining_uses);
    writer.w_u8(addon_state);
    xrr_write_scope(writer, scope_index, scope_section);
    writer.w_u8(gl_grenades);
    writer.w_u8(fire_mode);
    writer.w_u8(gl_mode);
    writer.w_u8(attached ? 1u : 0u);
    const u8 upg_count = upgrades.size() < 255
        ? static_cast<u8>(upgrades.size())
        : u8(255);
    writer.w_u8(upg_count);
    for (u8 i = 0; i < upg_count; ++i)
        writer.w_str(upgrades[i].c_str());

    xrr_write_se_blob_field(writer, instance_record);
    xrr_write_se_blob_field(writer, se_data_blob);
}

bool XrrItemSnapshot::read(XrrReader& rd)
{
    item_id = rd.r_u16();
    XrrStrView sec = rd.r_str();
    if (!rd.good()) return false;
    section.assign(sec.ptr, sec.len);

    condition      = rd.r_f32();
    ammo_count     = rd.r_u16();
    ammo_elapsed   = rd.r_u16();
    ammo_type      = rd.r_u8();
    remaining_uses = rd.r_u8();
    addon_state    = rd.r_u8();
    xrr_read_scope(rd, scope_index, scope_section);
    gl_grenades    = rd.r_u8();
    fire_mode      = rd.r_u8();
    gl_mode        = rd.r_u8();
    attached       = rd.r_u8() != 0;
    const u8 upg_count = rd.r_u8();
    if (!rd.good()) return false;

    upgrades.clear();
    upgrades.reserve(upg_count);
    for (u8 i = 0; i < upg_count; ++i)
    {
        XrrStrView upg = rd.r_str();
        if (!rd.good()) return false;
        upgrades.emplace_back(upg.ptr, upg.len);
    }

    if (!xrr_read_se_blob_field(rd, instance_record)) return false;
    if (!xrr_read_se_blob_field(rd, se_data_blob)) return false;
    return true;
}

XrrItemSnapshot XrrItemSnapshot::from_item(CInventoryItem* itm, bool with_se_data)
{
    XrrItemSnapshot snapshot;
    if (!itm) return snapshot;

    CGameObject& go = itm->object();
    snapshot.section   = go.cNameSect().c_str();
    snapshot.condition = itm->GetCondition();

    snapshot.item_id = static_cast<u16>(go.ID());

    if (CWeaponAmmo* ammo = smart_cast<CWeaponAmmo*>(&go))
        snapshot.ammo_count = ammo->m_boxCurr;

    if (CWeaponMagazined* mag = smart_cast<CWeaponMagazined*>(&go))
    {
        snapshot.ammo_elapsed = static_cast<u16>(mag->GetAmmoElapsed());
        snapshot.ammo_type    = mag->GetAmmoType();
        // Never initialised on a weapon without fire_modes.
        if (mag->HasFireModes())
            snapshot.fire_mode = static_cast<u8>(mag->GetFireModeIndex());
    }

    // PerformSwitchGL swaps the primary and GL magazines in grenade mode, so the read
    // above may be the GL's; re-read both mode-independently.
    if (CWeaponMagazinedWGrenade* glw = smart_cast<CWeaponMagazinedWGrenade*>(&go))
    {
        u16 prim_count; u8 prim_type, gl_count, gl_type;
        glw->GetCanonicalMagazines(prim_count, prim_type, gl_count, gl_type);
        snapshot.ammo_elapsed = prim_count;
        snapshot.ammo_type    = prim_type;
        // As the engine records it: a type past the packed byte's 2 bits reads as empty.
        snapshot.gl_grenades  = gl_type < 4 ? static_cast<u8>((gl_type << 6) | std::min<u8>(gl_count, 0x3F)) : u8(0);
        snapshot.gl_mode      = glw->GetGrenadeLauncherMode() ? 1 : 0;
    }

    if (CEatableItem* eat = itm->cast_eatable_item())
        snapshot.remaining_uses = eat->GetRemainingUses();

    if (CWeapon* wpn = smart_cast<CWeapon*>(&go))
    {
        snapshot.addon_state   = wpn->GetAddonsState();
        snapshot.scope_index   = wpn->m_cur_scope;
        snapshot.scope_section = xrr_scope_section(wpn);
    }

    const CInventoryItem::Upgrades_type& upgs = itm->upgardes();
    snapshot.upgrades.reserve(upgs.size());
    for (size_t i = 0; i < upgs.size(); ++i)
        snapshot.upgrades.emplace_back(upgs[i].c_str());

    if (const CAttachmentOwner* owner = smart_cast<const CAttachmentOwner*>(go.H_Parent()))
        snapshot.attached = owner->attached(itm);

    snapshot.instance_record = xrr_instance_record_bytes(itm->instance_record());

    if (with_se_data)
        snapshot.se_data_blob = xrr_capture_item_se_blob(static_cast<u16>(go.ID()));

    return snapshot;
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

    // The fills below are normal-mode values, so a weapon in grenade mode leaves it
    // for them and is set back last. Only when something changes: each switch fires
    // the zoom-type callback.
    CWeaponMagazinedWGrenade* glw = smart_cast<CWeaponMagazinedWGrenade*>(&go);
    // With a launcher on the snapshot, its count states the magazine, 0 included.
    const bool states_gl = glw && (glw->get_GrenadeLauncherStatus() == ALife::eAddonPermanent
                                   || (addon_state & CSE_ALifeItemWeapon::eWeaponAddonGrenadeLauncher));
    const bool was_gl = glw && glw->GetGrenadeLauncherMode();
    if (was_gl)
    {
        u16 prim_count; u8 prim_type, gl_count, gl_type;
        glw->GetCanonicalMagazines(prim_count, prim_type, gl_count, gl_type);
        const u8 want_gl_count = gl_grenades & 0x3F;
        if (prim_count != ammo_elapsed || prim_type != ammo_type
            || ((states_gl || want_gl_count > 0) && gl_count != want_gl_count)
            || glw->GetAddonsState() != addon_state)
            glw->SetGrenadeLauncherMode(false);
    }
    // Still in grenade mode means the canonical magazines already match, and the
    // live fields below are the swapped ones.
    const bool fill = !(glw && glw->GetGrenadeLauncherMode());

    if (CWeaponMagazined* mag = fill ? smart_cast<CWeaponMagazined*>(&go) : nullptr)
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

    // The launcher fires and is captured from m_magazine2, not iAmmoElapsed2, so
    // gate on the vector, not the count.
    if (glw && fill)
    {
        const u8 gl_count = gl_grenades & 0x3F;
        const u8 gl_type  = gl_grenades >> 6;
        if ((states_gl || gl_count > 0)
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
            for (const shared_str& upgrade : cur)
                ii->m_upgrades.push_back(upgrade);
        }
    }

    // After the upgrades, which the generated section is built from; before the addons, which
    // read it. set_instance_record queues the item's own rebuild and updates its server copy.
    if (xrr_instance_record_bytes(itm->instance_record()) != instance_record)
    {
        CSE_InstanceRecord record;
        xrr_instance_record_from_bytes(instance_record, record);
        itm->set_instance_record(record);
    }

    // After the upgrades, as net_Spawn orders them: install_upgrade_addon rebuilds m_scopes.
    if (CWeapon* wpn = smart_cast<CWeapon*>(&go))
        apply_weapon_addons(wpn, addon_state, scope_index, scope_section);

    // After the upgrades: a fire_modes upgrade resets the mode. SetFireMode clamps
    // an unknown index to 0, a mode the weapon may not have been in.
    if (fire_mode != XRR_WPN_MODE_UNSTATED)
        if (CWeaponMagazined* mag = smart_cast<CWeaponMagazined*>(&go))
            if (mag->HasFireModes() && fire_mode < mag->GetFireModesCount()
                && mag->GetFireModeIndex() != fire_mode)
                mag->SetFireMode(fire_mode);
    if (glw)
        glw->SetGrenadeLauncherMode(gl_mode != XRR_WPN_MODE_UNSTATED ? gl_mode != 0 : was_gl);

    xrr_apply_mirror_item_attached(itm, attached);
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
    it.fire_mode      = snap.fire_mode;
    it.gl_mode        = snap.gl_mode;
    it.addon_state    = snap.addon_state;
    it.scope_index    = snap.scope_index;
    it.scope_section  = std::move(snap.scope_section);
    it.remaining_uses = snap.remaining_uses;
    it.upgrades       = std::move(snap.upgrades);
    it.se_data_blob   = std::move(snap.se_data_blob);
    it.instance_record = std::move(snap.instance_record);
    it.slot           = slot;
    it.place          = place;
    return it;
}

// PeerInventoryItem wire form: writer and reader adjacent, to be read as a diff.

void PeerInventoryItem::write_entry(XrrWriter& writer) const
{
    writer.w_u32(peer_item_id);
    writer.w_str(section.c_str());
    writer.w_u16(count);
    writer.w_f32(condition);
    writer.w_u16(ammo_elapsed);
    writer.w_u8(ammo_type);
    writer.w_u8(gl_grenades);
    writer.w_u8(fire_mode);
    writer.w_u8(gl_mode);
    writer.w_u8(addon_state);
    xrr_write_scope(writer, scope_index, scope_section);
    writer.w_u8(slot);
    writer.w_u8(place);
    writer.w_u8(remaining_uses);
    const u8 upg_count = upgrades.size() < 255 ? static_cast<u8>(upgrades.size()) : u8(255);
    writer.w_u8(upg_count);
    for (u8 i = 0; i < upg_count; ++i)
        writer.w_str(upgrades[i].c_str());
    xrr_write_se_blob_field(writer, instance_record);
    xrr_write_se_blob_field(writer, se_data_blob);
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
    fire_mode      = rd.r_u8();
    gl_mode        = rd.r_u8();
    addon_state    = rd.r_u8();
    xrr_read_scope(rd, scope_index, scope_section);
    slot           = rd.r_u8();
    place          = rd.r_u8();
    remaining_uses = rd.r_u8();
    const u8 upg_count = rd.r_u8();
    upgrades.clear();
    upgrades.reserve(upg_count);
    for (u8 i = 0; i < upg_count; ++i)
    {
        XrrStrView sv = rd.r_str();
        // An overrun r_str yields an empty name, which would reach upgrade_install.
        if (!rd.good()) break;
        upgrades.emplace_back(sv.ptr, sv.len);
    }
    xrr_read_se_blob_field(rd, instance_record);
    xrr_read_se_blob_field(rd, se_data_blob);
    return rd.good();
}

XrrWeaponRecord xrr_read_weapon_record(CSE_Abstract* se)
{
    XrrWeaponRecord record;
    CSE_ALifeItemWeapon* wpn = se ? se->cast_item_weapon() : nullptr;
    if (!wpn) return record;
    if (const auto* magazined = smart_cast<CSE_ALifeItemWeaponMagazined*>(se))
        record.fire_mode = magazined->m_u8CurFireMode;
    const auto* wgl = smart_cast<CSE_ALifeItemWeaponMagazinedWGL*>(se);
    record.gl_mode = wgl && wgl->m_bGrenadeMode;
    if (record.gl_mode)
    {
        record.primary_known = false;
        const u8 count = u8(std::min<u16>(wpn->a_elapsed, 0x3F));
        record.gl_grenades = wpn->ammo_type < 4 ? u8((wpn->ammo_type << 6) | count) : u8(0);
        return record;
    }
    record.primary_count = wpn->a_elapsed;
    record.primary_type  = wpn->ammo_type;
    record.gl_grenades   = wpn->a_elapsed_grenades.pack_to_byte();
    return record;
}

void xrr_write_weapon_record_normal_layout(CSE_Abstract* se, u16 primary_count, u8 primary_type, u8 gl_grenades)
{
    CSE_ALifeItemWeapon* wpn = se ? se->cast_item_weapon() : nullptr;
    if (!wpn) return;
    const XrrWeaponRecord held = xrr_read_weapon_record(se);
    if (!held.gl_mode && held.primary_count == primary_count && held.primary_type == primary_type
        && held.gl_grenades == gl_grenades)
        return;
    auto* wgl = smart_cast<CSE_ALifeItemWeaponMagazinedWGL*>(se);
    // An offline copy's blob would restore its older magazines at online (load() only
    // adds rounds and switches mode); every fact it carried has a home of its own.
    const auto* dyn = smart_cast<CSE_ALifeDynamicObject*>(se);
    if (wgl && dyn && !dyn->m_bOnline && !se->client_data.empty())
    {
        xrr_world_rows_drop_kept_data(u16(se->ID));
        se->client_data.clear();
        Msg("[xrRazom] weapon record id=%u sec=%s: client_data dropped for a newer ammo fact%s",
            u32(se->ID), se->s_name.c_str(), held.gl_mode ? " (grenade mode, primary unknown)" : "");
    }
    wpn->a_elapsed = primary_count;
    wpn->ammo_type = primary_type;
    wpn->a_elapsed_grenades.unpack_from_byte(gl_grenades);
    if (wgl) wgl->m_bGrenadeMode = false;
}

// An unknown primary (a grenade-mode record) is rewritten only by a fact on the
// magazines; a launcher fact or removal still wins, since the blob kept would restore a
// spent grenade or the grenade mode.
void XrrItemSnapshot::write_weapon_record(CSE_Abstract* se) const
{
    CSE_ALifeItemWeapon* wpn = se ? se->cast_item_weapon() : nullptr;
    if (!wpn) return;
    const u8 launcher_bit = CSE_ALifeItemWeapon::eWeaponAddonGrenadeLauncher;
    const bool removes_launcher = (stated_mask & INV_F_ADDON_STATE)
                               && (wpn->m_addon_flags.get() & launcher_bit) && !(addon_state & launcher_bit);
    const bool primary_known = xrr_read_weapon_record(se).primary_known;
    const bool states_magazines = (stated_mask & (INV_F_AMMO_ELAPSED | INV_F_GL_GRENADES))
                               || (primary_known && (stated_mask & INV_F_AMMO_TYPE)) || removes_launcher;
    if (states_magazines)
        xrr_write_weapon_record_normal_layout(se, ammo_elapsed, ammo_type, removes_launcher ? u8(0) : gl_grenades);
}

void XrrItemSnapshot::bake_into_cse(CSE_Abstract* se) const
{
    if (!se) return;
    // Pre-filling a magazine would mint rounds the host's alife_create never had.
    if (section_defaults) return;
    if (CSE_ALifeInventoryItem* ii = se->cast_inventory_item())
    {
        ii->m_fCondition = condition;
        // Baked so net_Spawn_install_upgrades and an early save both keep them.
        ii->m_upgrades.clear();
        ii->m_upgrades.reserve(upgrades.size());
        for (const xr_string& upgrade : upgrades)
            ii->m_upgrades.push_back(shared_str(upgrade.c_str()));
        // g_sv_Spawn builds the generated section from it before Load runs.
        xrr_instance_record_from_bytes(instance_record, ii->m_instance);
    }
    if (CSE_ALifeItemAmmo* ammo = se->cast_item_ammo())
        ammo->a_elapsed = static_cast<u16>(ammo_count);
    else if (CSE_ALifeItemWeapon* wpn = se->cast_item_weapon())
    {
        write_weapon_record(se);
        wpn->m_addon_flags.assign(addon_state);
        wpn->m_cur_scope = scope_index;
        xrr_queue_scope_section(se, scope_section);
    }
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

    CSE_ALifeDynamicObject* parent = (parent_id != ALife::_OBJECT_ID(-1))
        ? ai().alife().objects().object(parent_id, true)
        : nullptr;

    // Nothing is materialising now: net_Spawn reads the CSE fields when it does.
    if (parent_id == ALife::_OBJECT_ID(-1) || !parent || !parent->m_bOnline)
    {
        CSE_Abstract* se = alife->spawn_item(snap.section.c_str(), pos, lvid, gvid, parent_id,
                                             true, xrr_requested_id);
        snap.bake_into_cse(se);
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
    snap.bake_into_cse(tmp);
    const u16 tmp_id = tmp->ID;
    tmp->Spawn_Write(packet, FALSE);
    alife->server().FreeID(tmp_id, 0);
    F_entity_Destroy(tmp);

    ClientID clientID;
    clientID.set(0xffff);
    u16 dummy;
    packet.r_begin(dummy);
    VERIFY(dummy == M_SPAWN);
    CSE_Abstract* spawned = alife->server().Process_spawn(packet, clientID);
    // The bake's waiting scope sits under the freed id, which no release will clear.
    if (!spawned)
        xrr_forget_pending_scope(tmp_id);
    return spawned;
}

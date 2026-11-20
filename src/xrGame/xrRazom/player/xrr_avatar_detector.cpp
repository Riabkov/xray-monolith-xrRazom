#include "stdafx.h"
#include "pch_script.h"
#include "xrr_peer_avatar.h"
#include "Flashlight.h"
#include "../Include/xrRender/Kinematics.h"

namespace
{
    // Read the way CFlashlight reads light_section; nullptr when it names no usable light.
    pcstr item_light_section(pcstr sec)
    {
        if (!pSettings->line_exist(sec, "light_section")) return nullptr;
        pcstr ls = pSettings->r_string(sec, "light_section");
        if (!pSettings->section_exist(ls)) return nullptr;
        if (!pSettings->line_exist(ls, "color") && !pSettings->line_exist(ls, "color_r2")) return nullptr;
        if (!pSettings->line_exist(ls, "range") && !pSettings->line_exist(ls, "range_r2")) return nullptr;
        return ls;
    }

    Fcolor item_light_color(pcstr ls)
    {
        return pSettings->r_fcolor(ls, pSettings->line_exist(ls, "color_r2") ? "color_r2" : "color");
    }

    float item_light_range(pcstr ls)
    {
        return pSettings->r_float(ls, pSettings->line_exist(ls, "range_r2") ? "range_r2" : "range");
    }

    // The item's own attach rows (radians), overridden by the actor-skeleton
    // xrr_hand_offset_* rows (degrees).
    Fmatrix held_device_offset(pcstr sec)
    {
        Fvector rot{ 0, 0, 0 };
        Fvector pos{ 0, 0, 0 };
        if (pSettings->line_exist(sec, "xrr_hand_offset_rot"))
        {
            rot = pSettings->r_fvector3(sec, "xrr_hand_offset_rot");
            rot.mul(PI / 180.f);
        }
        else if (pSettings->line_exist(sec, "attach_angle_offset"))
            rot = pSettings->r_fvector3(sec, "attach_angle_offset");

        if (pSettings->line_exist(sec, "xrr_hand_offset_pos"))
            pos = pSettings->r_fvector3(sec, "xrr_hand_offset_pos");
        else if (pSettings->line_exist(sec, "attach_position_offset"))
            pos = pSettings->r_fvector3(sec, "attach_position_offset");

        Fmatrix xform;
        xform.setHPB(VPUSH(rot));
        xform.c = pos;
        return xform;
    }
}

void CXrrPeerAvatar::reconcile_held_device()
{
    const u16 want = m_xrr_gear_known ? m_xrr_want_device_id : u16(-1);
    if (want != m_xrr_device_id)
    {
        // Not arrived yet: the item's OnItemTake reconciles again.
        CInventoryItem* item = find_inventory_item(want);
        if (want != u16(-1) && !item && m_xrr_device_id == u16(-1)) return;

        release_held_device(find_inventory_item(m_xrr_device_id));
        if (item)
            hold_device(item);
    }
    else if (m_xrr_device_attached && !attachedItem(m_xrr_device_id))
    {
        // A ruck move detached it (CInventoryOwner::OnItemRuck) and put its light out.
        if (CInventoryItem* item = find_inventory_item(m_xrr_device_id))
            hold_device(item);
    }
    if (CAttachableItem* held = attachedItem(m_xrr_device_id))
        if (CFlashlight* light = smart_cast<CFlashlight*>(&held->item()))
            light->xrr_switch_avatar_light(m_xrr_want_device_lit);
}

void CXrrPeerAvatar::hold_device(CInventoryItem* item)
{
    pcstr sec = item->object().cNameSect().c_str();
    m_xrr_device_id = item->object().ID();
    note_detector_section(sec);

    // Binoculars' model comes through the weapon channel.
    if (XrrDeviceTorso::classify(sec) == XrrDeviceTorso::eBinoculars) return;

    // The attachment callback indexes the bone unchecked.
    pcstr bone = READ_IF_EXISTS(pSettings, r_string, sec, "attach_bone_name", "bip01_l_hand");
    IKinematics* kinematics = smart_cast<IKinematics*>(Visual());
    if (!kinematics || kinematics->LL_BoneID(bone) == BI_NONE)
    {
        Msg("![xrRazom][detector] client=%u %s id=%u: the avatar has no bone '%s'",
            (unsigned)ID(), sec, (unsigned)m_xrr_device_id, bone);
        return;
    }

    item->xrr_set_attach(bone, held_device_offset(sec));
    // enable(true) attaches only on a false -> true edge.
    if (item->enabled())
        item->enable(false);
    m_xrr_device_attached = true;   // can_attach admits the device from here on
    item->enable(true);
    m_xrr_device_attached = attached(item);
    if (!m_xrr_device_attached)
    {
        item->enable(false);
        item->load_attach_position(sec);
        Msg("![xrRazom][detector] client=%u %s id=%u: attach refused",
            (unsigned)ID(), sec, (unsigned)m_xrr_device_id);
        return;
    }
    // In an inventory nothing poses the item's bones: they keep the physics shell's last
    // pose, or none. The hand offsets assume the bind pose.
    if (IKinematics* IK = smart_cast<IKinematics*>(item->object().Visual()))
    {
        IK->CalculateBones_Invalidate();
        IK->CalculateBones(TRUE);
    }
    Msg("[xrRazom][detector] client=%u holds %s id=%u bone=%s",
        (unsigned)ID(), sec, (unsigned)m_xrr_device_id, bone);
}

void CXrrPeerAvatar::release_held_device(CInventoryItem* item)
{
    if (item && m_xrr_device_attached)
    {
        if (CFlashlight* light = smart_cast<CFlashlight*>(item))
            light->xrr_switch_avatar_light(false);
        item->enable(false);
        item->load_attach_position(item->object().cNameSect().c_str());
    }
    if (m_xrr_device_id != u16(-1))
        Msg("[xrRazom][detector] client=%u releases id=%u", (unsigned)ID(), (unsigned)m_xrr_device_id);
    m_xrr_device_attached = false;
    m_xrr_device_id = u16(-1);
    note_detector_section(nullptr);
}

// No shadow: every observer would pay one shadowed point light per wearer.
void CXrrPeerAvatar::reconcile_worn_light()
{
    IKinematics* kinematics = smart_cast<IKinematics*>(Visual());
    m_xrr_worn_light_bone = kinematics ? kinematics->LL_BoneID("bip01_l_forearm") : BI_NONE;

    const u16 want = m_xrr_gear_known ? m_xrr_want_worn_light_id : u16(-1);
    if (want == m_xrr_worn_light_item) return;

    // Not arrived yet: the item's OnItemTake reconciles again.
    CInventoryItem* item = find_inventory_item(want);
    if (want != u16(-1) && !item && !m_xrr_worn_light) return;

    Msg("[xrRazom][worn-light] client=%u item %u -> %u%s",
        (unsigned)ID(), (unsigned)m_xrr_worn_light_item, (unsigned)want, item ? "" : " (not held yet)");
    m_xrr_worn_light.destroy();
    m_xrr_worn_light_item = item ? want : u16(-1);

    pcstr ls = item ? item_light_section(item->object().cNameSect().c_str()) : nullptr;
    if (!ls) return;

    m_xrr_worn_light = ::Render->light_create();
    m_xrr_worn_light->set_type(IRender_Light::POINT);
    m_xrr_worn_light->set_shadow(false);
    m_xrr_worn_light->set_color(item_light_color(ls));
    m_xrr_worn_light->set_range(item_light_range(ls));
    m_xrr_worn_light->set_active(true);
    update_worn_light();
}

void CXrrPeerAvatar::update_worn_light()
{
    if (!m_xrr_worn_light) return;

    Fvector pos;
    IKinematics* kinematics = smart_cast<IKinematics*>(Visual());
    if (kinematics && m_xrr_worn_light_bone < kinematics->LL_BoneCount())
    {
        Fmatrix xform;
        xform.mul_43(XFORM(), kinematics->LL_GetTransform(m_xrr_worn_light_bone));
        pos = xform.c;
    }
    else
        Center(pos);
    m_xrr_worn_light->set_position(pos);
}

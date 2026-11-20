#include "stdafx.h"
#include "pch_script.h"
#include "xrr_peer_avatar.h"
#include "xrr_prop.h"
#include "script_attachment_manager.h"
#include "../Include/xrRender/Kinematics.h"

bool g_xrr_trace_prop_sync = false;

static constexpr pcstr PROP_ATTACH_NAME = "xrr_mirror_prop";

void CXrrPeerAvatar::ensure_prop(pcstr section)
{
    if (g_xrr_trace_prop_sync)
        Msg("[xrRazom][prop] ensure_prop client=%u sec=%s", (unsigned)ID(), section ? section : "(null)");

    const xr_string new_sec = section ? section : "";
    if (new_sec == m_xrr_prop_sec) return;

    if (!m_xrr_prop_sec.empty())
        xrr_detach_prop(this);
    m_xrr_prop_sec.clear();

    if (!new_sec.empty() && xrr_attach_prop(this, new_sec.c_str()))
        m_xrr_prop_sec = new_sec;
}

void xrr_detach_prop(CGameObject* owner)
{
    owner->remove_child(PROP_ATTACH_NAME, true);
}

bool xrr_attach_prop(CGameObject* owner, pcstr sec)
{
    owner->remove_child(PROP_ATTACH_NAME, true);
    if (!pSettings->line_exist(sec, "visual"))
    {
        if (g_xrr_trace_prop_sync)
            Msg("![xrRazom][prop] section %s has no 'visual' line — skipping", sec);
        return false;
    }

    pcstr ogf = pSettings->r_string(sec, "visual");
    script_attachment* att = xr_new<script_attachment>(PROP_ATTACH_NAME, ogf);

    pcstr bone = "bip01_r_hand";
    if (pSettings->line_exist(sec, "attach_bone_name"))
        bone = pSettings->r_string(sec, "attach_bone_name");

    if (IKinematics* kinematics = smart_cast<IKinematics*>(owner->Visual()))
    {
        u16 bid = kinematics->LL_BoneID(bone);
        if (bid != BI_NONE)
            att->SetParentBone(bid);
    }

    if (pSettings->line_exist(sec, "xrr_hand_offset_pos"))
        att->SetPosition(pSettings->r_fvector3(sec, "xrr_hand_offset_pos"));
    else if (pSettings->line_exist(sec, "attach_position_offset"))
        att->SetPosition(pSettings->r_fvector3(sec, "attach_position_offset"));

    if (pSettings->line_exist(sec, "xrr_hand_offset_rot"))
        att->SetRotation(pSettings->r_fvector3(sec, "xrr_hand_offset_rot"));
    else if (pSettings->line_exist(sec, "attach_angle_offset"))
    {
        Fvector angles = pSettings->r_fvector3(sec, "attach_angle_offset");
        angles.mul(180.f / PI);
        att->SetRotation(angles);
    }

    owner->add_attachment(PROP_ATTACH_NAME, att);

    if (g_xrr_trace_prop_sync)
        Msg("[xrRazom][prop] attached visual %s to object=%u bone=%s",
            ogf, (unsigned)owner->ID(), bone);
    return true;
}

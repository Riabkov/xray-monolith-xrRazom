#include "stdafx.h"
#include "pch_script.h"
#include "xrr_mirror_registry.h"
#include "Level.h"
#include "GameObject.h"
#include "script_attachment_manager.h"
#include "../Include/xrRender/Kinematics.h"

// Peer-side cosmetic prop for the host's state_mgr_animation a=/d= directive
// (guitar, bottle, radio) on a mirror's hand bone; one slot per mirror.
// A pure-visual script_attachment, never a real item: the teardown reject pass
// never detaches a slotless bone-attached ruck item, which trips
// CAttachmentOwner::net_Destroy's attached_objects().empty() assert.

bool g_xrr_trace_prop_sync = false;

static constexpr pcstr PROP_ATTACH_NAME = "xrr_mirror_prop";

void MirrorRegistry::ensure_prop(u16 client_id, pcstr section, bool attached)
{
    if (g_xrr_trace_prop_sync)
        Msg("[xrRazom][prop] ensure_prop client=%u sec=%s attached=%d",
            (unsigned)client_id, section ? section : "(null)", (int)attached);
    if (!g_pGameLevel) return;

    CObject* obj = Level().Objects.net_Find(client_id);
    CGameObject* go = smart_cast<CGameObject*>(obj);
    if (!go) return;

    const xr_string new_sec = (attached && section) ? section : "";

    auto it = m_props.find(client_id);
    const xr_string cur_sec = (it != m_props.end()) ? it->second.section : xr_string();

    if (new_sec == cur_sec) return;

    if (!cur_sec.empty())
        go->remove_child(PROP_ATTACH_NAME, true);

    if (new_sec.empty())
    {
        m_props.erase(client_id);
        return;
    }

    pcstr sec = new_sec.c_str();
    if (!pSettings->line_exist(sec, "visual"))
    {
        if (g_xrr_trace_prop_sync)
            Msg("![xrRazom][prop] section %s has no 'visual' line — skipping", sec);
        m_props.erase(client_id);
        return;
    }

    pcstr ogf = pSettings->r_string(sec, "visual");
    script_attachment* att = xr_new<script_attachment>(PROP_ATTACH_NAME, ogf);

    pcstr bone = "bip01_r_hand";
    if (pSettings->line_exist(sec, "attach_bone_name"))
        bone = pSettings->r_string(sec, "attach_bone_name");

    if (IKinematics* K = smart_cast<IKinematics*>(go->Visual()))
    {
        u16 bid = K->LL_BoneID(bone);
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
        Fvector a = pSettings->r_fvector3(sec, "attach_angle_offset");
        a.mul(180.f / PI);
        att->SetRotation(a);
    }

    go->add_attachment(PROP_ATTACH_NAME, att);

    MirrorProp entry;
    entry.section = new_sec;
    m_props[client_id] = entry;

    if (g_xrr_trace_prop_sync)
        Msg("[xrRazom][prop] ensure_prop: attached visual %s to client=%u bone=%s",
            ogf, (unsigned)client_id, bone);
}

void MirrorRegistry::release_prop(u16 client_id)
{
    auto it = m_props.find(client_id);
    if (it == m_props.end()) return;

    if (g_pGameLevel)
    {
        if (CObject* obj = Level().Objects.net_Find(client_id))
            if (CGameObject* go = smart_cast<CGameObject*>(obj))
                go->remove_child(PROP_ATTACH_NAME, true);
    }
    m_props.erase(it);
}

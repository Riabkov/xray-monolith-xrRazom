#include "stdafx.h"
#include "pch_script.h"
#include "xrr_mirror_registry.h"
#include "xrr_device_torso.h"
#include "../net/xrr_net_manager.h"
#include "Level.h"
#include "GameObject.h"
#include "script_attachment_manager.h"
#include "../Include/xrRender/Kinematics.h"
#include "../Include/xrRender/KinematicsAnimated.h"
#include "ai/stalker/ai_stalker.h"
#include "stalker_animation_manager.h"

void MirrorRegistry::ensure_detector(u16 client_id, pcstr section)
{
    if (!g_pGameLevel) return;

    xr_string new_sec = section ? section : "";

    auto it = m_detector_sections.find(client_id);
    xr_string cur_sec = (it != m_detector_sections.end()) ? it->second : "";

    if (new_sec == cur_sec) return;
    m_detector_sections[client_id] = new_sec;

    CObject* obj = Level().Objects.net_Find(client_id);
    CGameObject* proxy_go = smart_cast<CGameObject*>(obj);
    CAI_Stalker* stalker = smart_cast<CAI_Stalker*>(obj);

    // Section-change channel (~human toggle rate) — log the transition so a
    // missing in-hand mesh is attributable (no CObject / no visual line /
    // bone miss) instead of silent.
    Msg("[xrRazom][detector] client=%u '%s' -> '%s' obj=%d",
        (unsigned)client_id, cur_sec.c_str(), new_sec.c_str(), obj ? 1 : 0);

    // Binoculars come through the weapon-equipment channel (ensure_weapon) which
    // already spawns the OGF; we only drive the torso FSM here. Detector/PDA have
    // no weapon-channel mirror and need this attachment.
    const bool is_binoc = (new_sec.find("binoc") != xr_string::npos);

    if (!cur_sec.empty() && proxy_go)
        proxy_go->remove_child("xrr_detector", true);

    if (!new_sec.empty() && !is_binoc && proxy_go && pSettings->line_exist(new_sec.c_str(), "visual"))
    {
        pcstr ogf = pSettings->r_string(new_sec.c_str(), "visual");
        script_attachment* att = xr_new<script_attachment>("xrr_detector", ogf);

        pcstr sec = new_sec.c_str();

        pcstr bone = "bip01_l_hand";
        if (pSettings->line_exist(sec, "attach_bone_name"))
            bone = pSettings->r_string(sec, "attach_bone_name");

        u16 bid = BI_NONE;
        if (IKinematics* K = smart_cast<IKinematics*>(proxy_go->Visual()))
        {
            bid = K->LL_BoneID(bone);
            if (bid != BI_NONE)
                att->SetParentBone(bid);
        }
        Msg("[xrRazom][detector] attach client=%u ogf=%s bone=%s(%u)",
            (unsigned)client_id, ogf, bone, (unsigned)bid);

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

        proxy_go->add_attachment("xrr_detector", att);
    }

    if (stalker)
    {
        IKinematicsAnimated* KA = smart_cast<IKinematicsAnimated*>(obj->Visual());
        if (!new_sec.empty())
        {
            if (KA)
            {
                XrrDeviceTorso::EType dtype;
                if (is_binoc)
                    dtype = XrrDeviceTorso::eBinoculars;
                else if (new_sec.find("pda") != xr_string::npos)
                    dtype = XrrDeviceTorso::ePDA;
                else
                    dtype = XrrDeviceTorso::eDetector;
                stalker->animation().device_torso().activate(dtype, KA);
            }
        }
        else
        {
            if (KA)
                stalker->animation().device_torso().deactivate(KA);
            else
                stalker->animation().device_torso().reset();
        }
    }
}

void MirrorRegistry::release_detector(u16 client_id)
{
    auto it = m_detector_sections.find(client_id);
    if (it == m_detector_sections.end())
        return;

    if (!it->second.empty() && g_pGameLevel)
    {
        if (CObject* obj = Level().Objects.net_Find(client_id))
        {
            if (CGameObject* go = smart_cast<CGameObject*>(obj))
                go->remove_child("xrr_detector", true);
            if (CAI_Stalker* stalker = smart_cast<CAI_Stalker*>(obj))
            {
                IKinematicsAnimated* KA = smart_cast<IKinematicsAnimated*>(obj->Visual());
                if (KA)
                    stalker->animation().device_torso().deactivate(KA);
                else
                    stalker->animation().device_torso().reset();
            }
        }
    }

    m_detector_sections.erase(it);
}

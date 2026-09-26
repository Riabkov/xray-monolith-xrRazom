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
#include "script_light_inline.h"

namespace
{
    // A plain script_attachment never frees its light (a Lua-attached one
    // belongs to Lua); this one owns it, so it dies with the attachment.
    class XrrLitAttachment : public script_attachment
    {
    public:
        XrrLitAttachment(pcstr name, pcstr ogf) : script_attachment(name, ogf) {}
        ~XrrLitAttachment() override
        {
            AttachmentScriptLight* light = DetachLight();
            xr_delete(light);
        }
    };

    // Read the way CFlashlight reads light_section. Only the spot casts shadows:
    // a long beam lighting through walls reads as broken, and omni shadows are costly.
    AttachmentScriptLight* make_item_light(pcstr sec)
    {
        if (!pSettings->line_exist(sec, "light_section")) return nullptr;
        pcstr ls = pSettings->r_string(sec, "light_section");
        if (!pSettings->section_exist(ls)) return nullptr;

        const int type = READ_IF_EXISTS(pSettings, r_s32, ls, "type", IRender_Light::POINT);
        if (type != IRender_Light::POINT && type != IRender_Light::SPOT) return nullptr;

        AttachmentScriptLight* light = xr_new<AttachmentScriptLight>();
        light->SetColor(pSettings->r_fcolor(ls, pSettings->line_exist(ls, "color_r2") ? "color_r2" : "color"));
        light->SetRange(pSettings->r_float(ls, pSettings->line_exist(ls, "range_r2") ? "range_r2" : "range"));
        if (type == IRender_Light::SPOT)
        {
            light->SetType(IRender_Light::SPOT);
            light->SetCone(deg2rad(READ_IF_EXISTS(pSettings, r_float, ls, "spot_angle", 65.f)));
            if (pSettings->line_exist(ls, "spot_texture"))
                light->SetTexture(pSettings->r_string(ls, "spot_texture"));
            light->SetShadow(true);
        }
        return light;
    }
}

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

    Msg("[xrRazom][detector] client=%u '%s' -> '%s' obj=%d",
        (unsigned)client_id, cur_sec.c_str(), new_sec.c_str(), obj ? 1 : 0);

    // Binoculars' model comes through the weapon channel; only their torso anims are driven here.
    const bool is_binoc = (new_sec.find("binoc") != xr_string::npos);

    if (!cur_sec.empty() && proxy_go)
        proxy_go->remove_child("xrr_detector", true);

    if (!new_sec.empty() && !is_binoc && proxy_go && pSettings->line_exist(new_sec.c_str(), "visual"))
    {
        pcstr ogf = pSettings->r_string(new_sec.c_str(), "visual");
        script_attachment* att = xr_new<XrrLitAttachment>("xrr_detector", ogf);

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

        if (AttachmentScriptLight* light = make_item_light(sec))
            att->AttachLight(light);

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

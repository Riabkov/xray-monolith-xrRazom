#include "stdafx.h"
#include "pch_script.h"
#include "xrr_mirror_registry.h"
#include "Level.h"
#include "GameObject.h"
#include "script_attachment_manager.h"
#include "../Include/xrRender/Kinematics.h"

// ── Mirror cosmetic prop (peer-side) ─────────────────────────────────────────
// Mirrors host's state_mgr_animation {a="<section>"}/{d="<section>"} directive
// (campfire guitar/harmonica, vodka bottle, hand radio) so the visual prop
// appears on the mirror NPC's hand bone during the synced animation.  Single
// tracked slot per mirror — re-attaching a different section replaces it.
//
// Attached as a pure-visual script_attachment (an OGF parented to a bone), NOT
// a real alife item.  This matches xrr_mirror_detector's "xrr_detector" and the
// proxy's "xrr_item_prop" (xrr_peer_anim.cpp).  A script_attachment is not a
// CObject/CSE: it never enters CAttachmentOwner::m_attached_objects, isn't
// serialized into saves, needs no reconciliation, and dies with the host NPC's
// CGameObject.  The previous spawn_item + CAttachmentOwner::enable() approach
// produced a real ruck item bone-attached with no slot — which the engine's
// teardown reject pass (DropItem detaches slot items only) never detached,
// tripping CAttachmentOwner::net_Destroy's R_ASSERT(attached_objects().empty())
// on level transition / quit.

// Verbose per-call trace.  Flip to true when debugging missed attach/detach
// events end-to-end (host bridge → wire → peer apply → script_attachment).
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

    // Idempotent: same prop already shown (or both empty) → nothing to do.
    if (new_sec == cur_sec) return;

    // Drop the previous prop visual, if any.
    if (!cur_sec.empty())
        go->remove_child(PROP_ATTACH_NAME, true);

    if (new_sec.empty())
    {
        m_props.erase(client_id);
        return;
    }

    // Build the new prop as a pure-visual bone attachment (mirrors
    // xrr_mirror_detector::ensure_detector's item-prop attach).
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

#include "stdafx.h"
#include "pch_script.h"

#include "xrRazom/core/xrr_engine_bridge.h"
#include "xrRazom/core/xrr_lifetime.h"
#include "xrRazom/net/xrr_net_manager.h"
#include "xrRazom/sync/xrr_tag_sync.h"
#include "xrRazom/sync/xrr_wounded.h"
#include "xrRazom/sync/xrr_chat.h"
#include "xrRazom/ui/xrr_nameplates.h"

#include "xrRazom/mirror/xrr_mirror_registry.h"

#include "Level.h"
#include "entity_alive.h"
#include "ui_base.h"
#include "UIGameCustom.h"
#include "UIStaticItem.h"
#include "string_table.h"

#include "../Include/xrRender/Kinematics.h"
#include "../xrEngine/vis_common.h"

#include <unordered_map>

namespace {

constexpr u32 NICK_COLOR = 0xffe6e6e6;
constexpr u32 DIST_COLOR = 0xff909090;

// Colour is baked into the DDS, so the quad renders untinted.
constexpr pcstr TEX_NEUTRAL = "ui\\ui_xrr_tag_neutral";
constexpr pcstr TEX_HOSTILE = "ui\\ui_xrr_tag_hostile";
constexpr float TEX_DIM = 64.f;

constexpr float ICON_SIZE_UI = 26.f;  // UI units

constexpr float HEAD_OFFSET_Y = 0.45f;
constexpr float BBOX_OFFSET_Y = 0.30f;
constexpr float SPOT_OFFSET_Y = 0.30f;

CUIStaticItem* s_icon_neutral = nullptr;
CUIStaticItem* s_icon_hostile = nullptr;

struct TagRenderObjectsState
{
    // Object id → head bone; BI_NONE = resolved, no head bone (the anchor falls back to the bbox top).
    std::unordered_map<u16, u16> head_bones;
};
XrrPerObjects<TagRenderObjectsState> s_objects;

CUIStaticItem* get_icon(bool hostile)
{
    CUIStaticItem*& slot = hostile ? s_icon_hostile : s_icon_neutral;
    if (!slot)
    {
        slot = xr_new<CUIStaticItem>();
        slot->CreateShader(hostile ? TEX_HOSTILE : TEX_NEUTRAL);
        slot->SetTextureRect(Frect().set(0.f, 0.f, TEX_DIM, TEX_DIM));
        slot->SetSize(Fvector2().set(ICON_SIZE_UI, ICON_SIZE_UI));
        slot->SetColor(0xffffffff);
    }
    return slot;
}

u16 resolve_head_bone(CObject* obj)
{
    std::unordered_map<u16, u16>& head_bones = s_objects->head_bones;
    auto it = head_bones.find(obj->ID());
    if (it != head_bones.end())
        return it->second;

    IKinematics* kinematics = smart_cast<IKinematics*>(obj->Visual());
    if (!kinematics) return BI_NONE;

    const u16 head = kinematics->LL_BoneID("bip01_head");
    head_bones[obj->ID()] = head;
    return head;
}

// Requires obj->Visual().
Fvector entity_anchor(CObject* obj)
{
    IKinematics* kinematics = smart_cast<IKinematics*>(obj->Visual());
    const u16 head_bone = kinematics ? resolve_head_bone(obj) : BI_NONE;
    if (kinematics && head_bone != BI_NONE)
    {
        kinematics->CalculateBones();
        Fmatrix xform;
        xform.mul(obj->XFORM(), kinematics->LL_GetTransform(head_bone));
        Fvector anchor = xform.c;
        anchor.y += HEAD_OFFSET_Y;
        return anchor;
    }
    Fvector anchor = obj->Position();
    anchor.y += obj->Visual()->getVisData().box.max.y + BBOX_OFFSET_Y;
    return anchor;
}

CObject* resolve_tag_entity(u16 host_id)
{
    return Level().Objects.net_Find(host_id);
}

bool project_point(const Fvector& world, float& out_x, float& out_y)
{
    Fvector4 v_res;
    Device.mFullTransform.transform(v_res, world);
    if (v_res.z < 0 || v_res.w < 0) return false;
    if (v_res.x < -1.f || v_res.x > 1.f || v_res.y < -1.f || v_res.y > 1.f) return false;

    out_x = (1.f + v_res.x) / 2.f * Device.dwWidth;
    out_y = (1.f - v_res.y) / 2.f * Device.dwHeight;
    return true;
}

} // namespace

static void xrr_render_tags()
{
    PROF_EVENT("xrr::tags");
    const xr_vector<XrrTag>& tags = xrr_tags();
    if (tags.empty()) return;

    if (!xrr_host() && !xrr_peer()) return;
    if (!g_pGameLevel) return;

    // pFontArial14's atlas is uppercase-only.
    CGameFont* pFont = UI().Font().pFontLetterica16Russian;
    if (!pFont) return;
    const float line_h = pFont->GetHeight();
    const STRING_VALUE m_unit = CStringTable().translate("st_xrr_unit_m");

    const float to_ui_x = UI_BASE_WIDTH / float(Device.dwWidth);
    const float to_ui_y = UI_BASE_HEIGHT / float(Device.dwHeight);
    const float icon_w_px = ICON_SIZE_UI / to_ui_x;
    const float icon_h_px = ICON_SIZE_UI / to_ui_y;

    for (auto it = tags.begin(); it != tags.end(); ++it)
    {
        if (it->map_only)
            continue;

        // An entity that does not resolve right now (mirror not spawned yet, NPC
        // offline) only skips drawing.
        Fvector anchor{};
        bool have_anchor = false;
        if (it->kind == 1)
        {
            CObject* obj = resolve_tag_entity(it->host_id);
            CEntityAlive* alive = obj ? smart_cast<CEntityAlive*>(obj) : nullptr;
            if (obj && !obj->getDestroy() && obj->Visual() && !(alive && !alive->g_Alive()))
            {
                anchor = entity_anchor(obj);
                have_anchor = true;
            }
        }
        else
        {
            anchor = it->pos;
            anchor.y += SPOT_OFFSET_Y;
            have_anchor = true;
        }

        float px = 0.f, py = 0.f;
        if (have_anchor && project_point(anchor, px, py))
        {
            string32 dist_buf;
            const int dist = int(Device.vCameraPosition.distance_to(anchor));
            xr_sprintf(dist_buf, "%d%s", dist, m_unit.c_str());

            const float text_half_w = _max(pFont->SizeOf_(it->nick.c_str()), pFont->SizeOf_(dist_buf)) * 0.5f;
            const float half_w = _max(text_half_w, icon_w_px * 0.5f);

            // Measure ADS proximity against the un-lifted rect so sliding never oscillates.
            const XrrAdsOverlayEffect ads = xrr_hud_ads_effect(
                px - half_w, py - icon_h_px, px + half_w, py + 2.f + 2.f * line_h);
            const u32 alpha = iFloor(255.f * ads.alpha_scale);
            if (alpha == 0) continue;

            const float y = py - ads.lift_px;
            const float ui_x = px * to_ui_x;
            const float ui_y = y * to_ui_y;

            CUIStaticItem* icon = get_icon(it->hostile != 0);
            icon->SetPos(ui_x - ICON_SIZE_UI * 0.5f, ui_y - ICON_SIZE_UI);
            icon->SetColor(subst_alpha(0xffffffff, alpha));
            icon->Render();

            // CGameFont::Out is printf-style: nicknames go through "%s".
            pFont->SetAligment(CGameFont::alCenter);
            pFont->SetColor(subst_alpha(NICK_COLOR, alpha));
            pFont->Out(px, y + 2.f, "%s", it->nick.c_str());
            pFont->SetColor(subst_alpha(DIST_COLOR, alpha));
            pFont->Out(px, y + 2.f + line_h, "%s", dist_buf);
        }
    }
}

void xrr_render_hud()
{
    xrr_hud_update_aim_fade();
    xrr_render_tags();
    xrr_render_nameplates();
    xrr_render_wounded();
    xrr_render_chat();
}

void xrr_tag_render_destroy()
{
    xr_delete(s_icon_neutral);
    xr_delete(s_icon_hostile);
}

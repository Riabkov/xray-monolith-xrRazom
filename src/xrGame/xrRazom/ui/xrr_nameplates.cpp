#include "stdafx.h"
#include "pch_script.h"

#include "xrRazom/core/xrr_engine_bridge.h"
#include "xrRazom/core/xrr_lifetime.h"
#include "xrRazom/core/xrr_settings.h"
#include "xrRazom/net/xrr_net_manager.h"
#include "xrRazom/ui/xrr_nameplates.h"
#include "xrRazom/net/xrr_net_health.h"

#include "Level.h"
#include "Actor.h"
#include "entity_alive.h"
#include "InventoryOwner.h"
#include "ui_base.h"
#include "UIGameCustom.h"
#include "UIStaticItem.h"
#include "string_table.h"
#include "ui/UITextureMaster.h"

#include "../Include/xrRender/Kinematics.h"
#include "../Include/xrRender/UIRender.h"
#include "../xrEngine/IGame_Persistent.h"

#include <unordered_map>

namespace {

constexpr u32 NAME_COLOR = 0xffe6e6e6;
constexpr u32 DIST_COLOR = 0xff909090;

// World clearance above bip01_head (to clear helmets) plus screen-pixel gap
// below the bottom-most text line so the stack never drops onto the head.
constexpr float HEAD_OFFSET_Y = 0.25f;
constexpr float HEAD_GAP_PX   = 4.f;

// The voice marker is a square one text line high, this many lines right of the nick.
constexpr float VOICE_GAP = 0.25f;

// Shared ADS fade and upward lift for markers near the reticle. Radii and lift
// are fractions of the screen height, measured from the screen centre.
constexpr float AIM_FADE_INNER = 0.08f;
constexpr float AIM_FADE_OUTER = 0.18f;
constexpr float AIM_FADE_TIME  = 0.15f; // seconds
constexpr float ADS_LIFT_FRAC  = 0.04f; // ~43 px at 1080p

// Distance fade begins at this fraction of g_xrr_nameplate_distance.
constexpr float DIST_FADE_START_FRAC = 0.70f;

float s_aim_fade = 0.f;

struct NameplateObjectsState
{
    // Object id → head bone; BI_NONE = resolved, no head bone.
    std::unordered_map<u16, u16> head_bones;
};
XrrPerObjects<NameplateObjectsState> s_objects;

const XrrVoiceGlyph* nameplate_voice_glyph(u64 speaker_key)
{
    if (xrr_voice_is_muted(speaker_key))
        return xrr_voice_talk_glyph(XRR_VTALK_MUTED);
    return xrr_voice_talk_glyph(xrr_voice_talk_state(speaker_key));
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

bool project_head(CObject* obj, IKinematics* kinematics, u16 head_bone,
                  float& out_x, float& out_y)
{
    Fmatrix xform;
    xform.mul(obj->XFORM(), kinematics->LL_GetTransform(head_bone));
    xform.c.y += HEAD_OFFSET_Y;

    Fvector4 v_res;
    Device.mFullTransform.transform(v_res, xform.c);
    if (v_res.z < 0 || v_res.w < 0) return false;
    if (v_res.x < -1.f || v_res.x > 1.f || v_res.y < -1.f || v_res.y > 1.f) return false;

    out_x = (1.f + v_res.x) / 2.f * Device.dwWidth;
    out_y = (1.f - v_res.y) / 2.f * Device.dwHeight;
    return true;
}

float distance_alpha_scale(float dist)
{
    const int max_dist = g_xrr_nameplate_distance;
    if (max_dist <= 0) return 1.f;
    const float max_f = float(max_dist);
    if (dist >= max_f) return 0.f;
    const float fade_start = max_f * DIST_FADE_START_FRAC;
    if (dist <= fade_start) return 1.f;
    return (max_f - dist) / (max_f - fade_start);
}

void draw_voice_glyph(float x_px, float y_px, float size_px,
                      const XrrVoiceGlyph* glyph, u32 alpha)
{
    const float to_ui_x = UI_BASE_WIDTH / float(Device.dwWidth);
    const float to_ui_y = UI_BASE_HEIGHT / float(Device.dwHeight);

    CUIStaticItem item;
    CUITextureMaster::InitTexture(glyph->texture, &item,
                                  UIRender->UpdateShaderName(glyph->texture, "hud\\default"));
    item.SetSize(Fvector2().set(size_px * to_ui_x, size_px * to_ui_y));
    item.SetPos(x_px * to_ui_x, y_px * to_ui_y);
    const u32 scaled_a = (color_get_A(glyph->color) * alpha) / 255u;
    item.SetColor(subst_alpha(glyph->color, scaled_a));
    item.Render();
}

} // namespace

void xrr_hud_update_aim_fade()
{
    const bool aiming = g_actor && g_actor->IsZoomAimingMode();
    const float step = Device.fTimeDelta / AIM_FADE_TIME;
    s_aim_fade = aiming ? _min(1.f, s_aim_fade + step) : _max(0.f, s_aim_fade - step);
}

XrrAdsOverlayEffect xrr_hud_ads_effect(float left, float top, float right, float bottom)
{
    if (s_aim_fade <= 0.f)
        return { 1.f, 0.f };

    const float cx = Device.dwWidth * 0.5f;
    const float cy = Device.dwHeight * 0.5f;
    const float near_x = (cx < left) ? left : ((cx > right) ? right : cx);
    const float near_y = (cy < top) ? top : ((cy > bottom) ? bottom : cy);
    const float dx = near_x - cx;
    const float dy = near_y - cy;
    const float dist = _sqrt(dx * dx + dy * dy) / float(Device.dwHeight);

    float near_centre = 1.f - (dist - AIM_FADE_INNER) / (AIM_FADE_OUTER - AIM_FADE_INNER);
    clamp(near_centre, 0.f, 1.f);

    const float weight = s_aim_fade * near_centre;
    float min_alpha = float(g_xrr_ads_overlay_alpha) / 100.f;
    clamp(min_alpha, 0.f, 1.f);

    return {
        1.f - (1.f - min_alpha) * weight,
        ADS_LIFT_FRAC * float(Device.dwHeight) * weight
    };
}

void xrr_render_nameplates()
{
    PROF_EVENT("xrr::nameplates");
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr) return;

    const auto& dummies = mgr->dummies().netid_to_id();
    if (dummies.empty()) return;

    if (!xrr_setting(XRR_SET_SHOW_NAMES)) return;

    // pFontArial14's atlas is uppercase-only.
    CGameFont* pFont = UI().Font().pFontLetterica16Russian;
    if (!pFont) return;

    const float line_h = pFont->GetHeight();
    const STRING_VALUE m_unit = CStringTable().translate("st_xrr_unit_m");

    for (const auto& kv : dummies)
    {
        const u16 avatar_id = kv.second;

        CObject* obj = Level().Objects.net_Find(avatar_id);
        if (!obj || obj->getDestroy()) continue;

        CEntityAlive* alive = smart_cast<CEntityAlive*>(obj);
        if (!alive || !alive->g_Alive()) continue;
        if (!obj->Visual()) continue;

        Fvector to_proxy;
        to_proxy.sub(obj->Position(), Device.vCameraPosition);
        if (to_proxy.dotproduct(Device.vCameraDirection) < 0.f) continue;

        const float dist_f = to_proxy.magnitude();
        const float dist_scale = distance_alpha_scale(dist_f);
        if (dist_scale <= 0.f) continue;

        // The proxy's own name, not peer_nickname(): only the host populates that.
        CInventoryOwner* inv = smart_cast<CInventoryOwner*>(obj);
        if (!inv) continue;
        LPCSTR nick = inv->Name();
        if (!nick || !*nick) continue;

        const u16 head_bone = resolve_head_bone(obj);
        if (head_bone == BI_NONE) continue;

        IKinematics* kinematics = smart_cast<IKinematics*>(obj->Visual());
        if (!kinematics) continue;
        kinematics->CalculateBones();

        float px = 0.f, py = 0.f;
        if (!project_head(obj, kinematics, head_bone, px, py)) continue;

        string32 dist_buf;
        xr_sprintf(dist_buf, "%d%s", int(dist_f), m_unit.c_str());

        const float nick_w = pFont->SizeOf_(nick);
        const float half_w = _max(nick_w, pFont->SizeOf_(dist_buf)) * 0.5f;
        const float base_bottom = py - HEAD_GAP_PX;

        const XrrVoiceGlyph* glyph = nameplate_voice_glyph(kv.first);
        const float glyph_left = px + nick_w * 0.5f + VOICE_GAP * line_h;
        const float right = glyph ? _max(px + half_w, glyph_left + line_h) : (px + half_w);

        // Measure ADS proximity against the un-lifted rect so lifting never oscillates.
        const XrrAdsOverlayEffect ads = xrr_hud_ads_effect(
            px - half_w, base_bottom - 2.f * line_h, right, py);
        const u32 alpha = iFloor(255.f * dist_scale * ads.alpha_scale);
        if (alpha == 0) continue;

        const float bottom = base_bottom - ads.lift_px;
        const float dist_y = bottom - line_h;
        const float nick_y = bottom - 2.f * line_h;

        // CGameFont::Out is printf-style: a '%' in a nickname used as the format crashes.
        pFont->SetAligment(CGameFont::alCenter);
        pFont->SetColor(subst_alpha(NAME_COLOR, alpha));
        pFont->Out(px, nick_y, "%s", nick);
        pFont->SetColor(subst_alpha(DIST_COLOR, alpha));
        pFont->Out(px, dist_y, "%s", dist_buf);

        if (glyph)
            draw_voice_glyph(glyph_left, nick_y, line_h, glyph, alpha);
    }
}

void xrr_render_world_overlays()
{
    xrr_render_net_health();
}

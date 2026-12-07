#include "stdafx.h"
#include "pch_script.h"

#include "xrRazom/core/xrr_engine_bridge.h"
#include "xrRazom/core/xrr_lifetime.h"
#include "xrRazom/net/xrr_net_manager.h"
#include "xrRazom/ui/xrr_nameplates.h"
#include "xrRazom/net/xrr_net_health.h"

#include "Level.h"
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

#include <atomic>
#include <unordered_map>

namespace {

constexpr u32 NAME_COLOR = 0xffe6e6e6;
constexpr u32 DIST_COLOR = 0xff909090;

constexpr float HEAD_OFFSET_Y = 0.30f;

// The voice marker is a square one text line high, this many lines left of the nick.
constexpr float VOICE_GAP = 0.25f;

// Distance-size constants from CActor::RenderText.
constexpr float MID_SIZE = 0.097f;
constexpr float UP_SIZE  = 0.33f;

struct NameplateObjectsState
{
    // Object id → head bone; BI_NONE = resolved, no head bone.
    std::unordered_map<u16, u16> head_bones;
};
XrrPerObjects<NameplateObjectsState> s_objects;

// Pushed from Lua: render runs concurrently with mt_Thread's a-life update, which
// calls into Lua, so the render path must never touch the lua_State.
std::atomic<bool> s_show_names{ false };

// Screen pixels. Written by the world pass, drawn by the UI pass of the same frame.
struct VoiceMarker
{
    float                x;
    float                y;
    float                size;
    const XrrVoiceGlyph* glyph;
};
xr_vector<VoiceMarker> s_voice_markers;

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

    Fvector v0 = xform.c, v1 = xform.c;
    v1.add(Device.vCameraTop);

    Fvector v0r, v1r;
    Device.mFullTransform.transform(v0r, v0);
    Device.mFullTransform.transform(v1r, v1);
    const float size = v1r.distance_to(v0r);

    const float delta_up = (size < MID_SIZE) ? UP_SIZE : UP_SIZE * (MID_SIZE / size);
    xform.c.y += HEAD_OFFSET_Y + delta_up;

    Fvector4 v_res;
    Device.mFullTransform.transform(v_res, xform.c);
    if (v_res.z < 0 || v_res.w < 0) return false;
    if (v_res.x < -1.f || v_res.x > 1.f || v_res.y < -1.f || v_res.y > 1.f) return false;

    out_x = (1.f + v_res.x) / 2.f * Device.dwWidth;
    out_y = (1.f - v_res.y) / 2.f * Device.dwHeight;
    return true;
}

} // namespace

static void xrr_render_nameplates()
{
    PROF_EVENT("xrr::nameplates");
    s_voice_markers.clear();
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr) return;

    const auto& dummies = mgr->dummies().netid_to_id();
    if (dummies.empty()) return;

    if (!s_show_names.load(std::memory_order_relaxed)) return;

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

        float x = 0.f, y = 0.f;
        if (!project_head(obj, kinematics, head_bone, x, y)) continue;

        string32 dist_buf;
        const int dist = int(Device.vCameraPosition.distance_to(obj->Position()));
        xr_sprintf(dist_buf, "%d%s", dist, m_unit.c_str());

        // CGameFont::Out is printf-style: a '%' in a nickname used as the format crashes.
        pFont->SetAligment(CGameFont::alCenter);
        pFont->SetColor(NAME_COLOR);
        pFont->Out(x, y, "%s", nick);
        pFont->SetColor(DIST_COLOR);
        pFont->Out(x, y + line_h, "%s", dist_buf);

        if (const XrrVoiceGlyph* glyph = nameplate_voice_glyph(kv.first))
        {
            const float left = x - pFont->SizeOf_(nick) * 0.5f - VOICE_GAP * line_h - line_h;
            s_voice_markers.push_back({ left, y, line_h, glyph });
        }
    }
}

void xrr_render_nameplate_voice()
{
    if (s_voice_markers.empty()) return;

    const float to_ui_x = UI_BASE_WIDTH / float(Device.dwWidth);
    const float to_ui_y = UI_BASE_HEIGHT / float(Device.dwHeight);

    for (const VoiceMarker& marker : s_voice_markers)
    {
        CUIStaticItem item;
        CUITextureMaster::InitTexture(marker.glyph->texture, &item,
                                      UIRender->UpdateShaderName(marker.glyph->texture, "hud\\default"));
        item.SetSize(Fvector2().set(marker.size * to_ui_x, marker.size * to_ui_y));
        item.SetPos(marker.x * to_ui_x, marker.y * to_ui_y);
        item.SetColor(marker.glyph->color);
        item.Render();
    }
}

void xrr_render_world_overlays()
{
    xrr_render_nameplates();
    xrr_render_net_health();
}

void xrr_nameplates_set_show(bool on)
{
    s_show_names.store(on, std::memory_order_relaxed);
}

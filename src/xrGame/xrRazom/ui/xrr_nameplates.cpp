#include "stdafx.h"
#include "pch_script.h"

#include "xrRazom/core/xrr_engine_bridge.h"
#include "xrRazom/net/xrr_net_manager.h"

#include "Level.h"
#include "entity_alive.h"
#include "InventoryOwner.h"
#include "ui_base.h"
#include "UIGameCustom.h"

#include "../Include/xrRender/Kinematics.h"
#include "../xrEngine/IGame_Persistent.h"

#include <atomic>
#include <unordered_map>

namespace {

// White-ish for the name, darker grey for the distance.
constexpr u32 NAME_COLOR = 0xffe6e6e6;
constexpr u32 DIST_COLOR = 0xff909090;

// Lift the name above the head bone (world-space metres).
constexpr float HEAD_OFFSET_Y = 0.30f;

// Distance-size constants lifted verbatim from CActor::RenderText.
constexpr float MID_SIZE = 0.097f;
constexpr float UP_SIZE  = 0.33f;

// Head-bone-id cache keyed by object local id. BI_NONE means resolved-and-missing.
std::unordered_map<u16, u16> s_head_bone_cache;

// MCM toggle cached at C++ side. NEVER read Lua from the render path: OnRender
// runs concurrently with the secondary thread (device.cpp releases mt_csEnter
// just before rendering, and mt_Thread then runs CALifeUpdateManager::update
// → luabind call_member → Lua). Touching the same lua_State from both threads
// is a torn-read race that surfaces as "attempt to call a nil value" in
// random sim_squad / AXR scripts. Lua side pushes the value into this atomic
// via xrr_nameplates_set_show; render-time reads are wait-free.
std::atomic<bool> s_show_names{ false };

u16 resolve_head_bone(CObject* obj)
{
    auto it = s_head_bone_cache.find(obj->ID());
    if (it != s_head_bone_cache.end())
        return it->second;

    IKinematics* K = smart_cast<IKinematics*>(obj->Visual());
    if (!K) return BI_NONE;

    const u16 head = K->LL_BoneID("bip01_head");
    s_head_bone_cache[obj->ID()] = head;
    return head;
}

// Project the head bone to screen space using the same distance-scaling
// math as CActor::RenderText.  Returns false when the result would land
// off-screen or behind the camera.  pdup outputs the world-space lift the
// distance-scale added — currently unused (single-line layout draws name
// + distance as two separate Out() calls below the projected anchor).
bool project_head(CObject* obj, IKinematics* K, u16 head_bone,
                  float& out_x, float& out_y)
{
    Fmatrix M;
    M.mul(obj->XFORM(), K->LL_GetTransform(head_bone));

    Fvector v0 = M.c, v1 = M.c;
    v1.add(Device.vCameraTop);

    Fvector v0r, v1r;
    Device.mFullTransform.transform(v0r, v0);
    Device.mFullTransform.transform(v1r, v1);
    const float size = v1r.distance_to(v0r);

    const float delta_up = (size < MID_SIZE) ? UP_SIZE : UP_SIZE * (MID_SIZE / size);
    M.c.y += HEAD_OFFSET_Y + delta_up;

    Fvector4 v_res;
    Device.mFullTransform.transform(v_res, M.c);
    if (v_res.z < 0 || v_res.w < 0) return false;
    if (v_res.x < -1.f || v_res.x > 1.f || v_res.y < -1.f || v_res.y > 1.f) return false;

    out_x = (1.f + v_res.x) / 2.f * Device.dwWidth;
    out_y = (1.f - v_res.y) / 2.f * Device.dwHeight;
    return true;
}

} // namespace

void xrr_render_nameplates()
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr) return;

    const auto& dummies = mgr->dummies().netid_to_client();
    if (dummies.empty()) return;

    if (!s_show_names.load(std::memory_order_relaxed)) return;

    // pFontArial14's atlas is uppercase-only in vanilla x-ray, which mangles
    // peer nicknames (e.g. "Killya" → "KILLYA"). Letterica16 has lowercase
    // glyphs — same font Actor_Feel uses for the pickup-info HUD text.
    CGameFont* pFont = UI().Font().pFontLetterica16Russian;
    if (!pFont) return;

    const float line_h = pFont->GetHeight();

    for (const auto& kv : dummies)
    {
        const u16 client_id = kv.second;

        CObject* obj = Level().Objects.net_Find(client_id);
        if (!obj || obj->getDestroy()) continue;

        CEntityAlive* alive = smart_cast<CEntityAlive*>(obj);
        if (!alive || !alive->g_Alive()) continue;
        if (!obj->Visual()) continue;

        // Camera-direction cull: skip proxies behind the camera.
        Fvector to_proxy;
        to_proxy.sub(obj->Position(), Device.vCameraPosition);
        if (to_proxy.dotproduct(Device.vCameraDirection) < 0.f) continue;

        // Nickname source: the proxy entity itself carries the name in
        // CInventoryOwner::m_game_name (populated during spawn from the peer's
        // nickname).  Works on both host AND peer perspectives — unlike
        // XrrPlayerManager::peer_nickname() which only the host populates.
        CInventoryOwner* inv = smart_cast<CInventoryOwner*>(obj);
        if (!inv) continue;
        LPCSTR nick = inv->Name();
        if (!nick || !*nick) continue;

        const u16 head_bone = resolve_head_bone(obj);
        if (head_bone == BI_NONE) continue;

        IKinematics* K = smart_cast<IKinematics*>(obj->Visual());
        if (!K) continue;
        K->CalculateBones();

        float x = 0.f, y = 0.f;
        if (!project_head(obj, K, head_bone, x, y)) continue;

        string32 dist_buf;
        const int dist = int(Device.vCameraPosition.distance_to(obj->Position()));
        xr_sprintf(dist_buf, "%dm", dist);

        // CGameFont::Out is printf-style varargs. NEVER pass a user-controlled
        // string as the format argument — a stray '%' in a nickname turns into
        // a varargs read of garbage memory and crashes hard.
        pFont->SetAligment(CGameFont::alCenter);
        pFont->SetColor(NAME_COLOR);
        pFont->Out(x, y, "%s", nick);
        pFont->SetColor(DIST_COLOR);
        pFont->Out(x, y + line_h, "%s", dist_buf);
    }
}

void xrr_nameplates_reset()
{
    s_head_bone_cache.clear();
}

void xrr_nameplates_set_show(bool on)
{
    s_show_names.store(on, std::memory_order_relaxed);
}

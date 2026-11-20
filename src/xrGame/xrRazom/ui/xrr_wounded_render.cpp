#include "stdafx.h"
#include "pch_script.h"

#include "xrRazom/core/xrr_engine_bridge.h"
#include "xrRazom/sync/xrr_wounded.h"

#include "Level.h"
#include "string_table.h"
#include "xr_level_controller.h"
#include "ui_base.h"

// Wounded / rescue HUD: the downed player's own hint, and the rescuer's hold
// prompt with a hold-progress ring. Typography copies vanilla's maingame.xml
// `quick_info` line; the hint sits above it so vanilla's quick_info never covers it.

namespace {

constexpr u32 HINT_COLOR   = 0xffd05050;
constexpr u32 PROMPT_COLOR = 0xffe1e1fa;
constexpr u32 NEED_COLOR   = 0xffd0a050;

constexpr float PROMPT_Y_UI = 670.f;       // maingame.xml quick_info y
constexpr float HINT_Y_UI   = 600.f;

// Fractions of screen height: UI space stretches per axis, so a circle in UI
// units draws as an ellipse off 4:3.
constexpr float RING_RADIUS_FRAC = 0.01875f;
constexpr float RING_THICKNESS   = 0.22f;      // of the outer radius
constexpr u32   RING_SEGMENTS    = 96;
constexpr u32   TRACK_COLOR      = 0x50ffffff;
constexpr u32   FILL_COLOR       = 0xffe1e1fa;

ui_shader* s_shader = nullptr;

ui_shader& ring_shader()
{
    if (!s_shader)
    {
        s_shader = xr_new<ui_shader>();
        (*s_shader)->create("hud\\crosshair");   // untextured, blended
    }
    return *s_shader;
}

pcstr use_key_name()
{
    const _binding& binding = g_key_bindings[kUSE];
    if (binding.m_keyboard[0] && !binding.m_keyboard[0]->key_local_name.empty())
        return binding.m_keyboard[0]->key_local_name.c_str();
    return "F";
}

void draw_line(float y_ui, u32 color, pcstr text)
{
    CGameFont* font = UI().Font().pFontGraffiti22Russian;
    if (!font) return;
    font->SetAligment(CGameFont::alCenter);
    font->SetColor(color);
    // CGameFont::Out is printf-style: text goes through "%s".
    font->Out(Device.dwWidth * 0.5f, Device.dwHeight * (y_ui / UI_BASE_HEIGHT), "%s", text);
}

// Sutherland–Hodgman clip of a convex polygon to y >= y_line (screen y grows
// downward). A quad clipped by one line yields at most 5 vertices.
u32 clip_below(const Fvector2* in, u32 count, float y_line, Fvector2* out)
{
    u32 out_count = 0;
    for (u32 i = 0; i < count; ++i)
    {
        const Fvector2& from = in[i];
        const Fvector2& to = in[(i + 1) % count];
        const bool a_in = from.y >= y_line;
        const bool b_in = to.y >= y_line;
        if (a_in) out[out_count++] = from;
        if (a_in != b_in)
        {
            const float fraction = (y_line - from.y) / (to.y - from.y);
            out[out_count++].set(from.x + (to.x - from.x) * fraction, y_line);
        }
    }
    return out_count;
}

void push_fan(const Fvector2* points, u32 count, u32 color)
{
    for (u32 vertex = 1; vertex + 1 < count; ++vertex)
    {
        UIRender->PushPoint(points[0].x,     points[0].y,     0, color, 0.f, 0.f);
        UIRender->PushPoint(points[vertex].x,     points[vertex].y,     0, color, 0.f, 0.f);
        UIRender->PushPoint(points[vertex + 1].x, points[vertex + 1].y, 0, color, 0.f, 0.f);
    }
}

// Filled bottom-to-top up to a water line at `frac` of the ring's height.
void draw_ring(float cx, float cy, float r_in, float r_out, float frac, u32 color)
{
    if (frac <= 0.f) return;
    const float y_line = (frac >= 1.f) ? (cy - r_out)
                                       : (cy + r_out - 2.f * r_out * frac);

    UIRender->SetShader(*ring_shader());
    UIRender->CacheSetCullMode(IUIRender::cmNONE);
    // Upper bound: a clipped quad fans into at most 3 triangles.
    UIRender->StartPrimitive(RING_SEGMENTS * 9, IUIRender::ptTriList, UI().m_currentPointType);

    for (u32 i = 0; i < RING_SEGMENTS; ++i)
    {
        const float a0 = PI_MUL_2 * (float(i)     / float(RING_SEGMENTS));
        const float a1 = PI_MUL_2 * (float(i + 1) / float(RING_SEGMENTS));
        const float s0 = _sin(a0), c0 = _cos(a0);
        const float s1 = _sin(a1), c1 = _cos(a1);

        Fvector2 quad[4], clipped[8];
        quad[0].set(cx + r_out * s0, cy - r_out * c0);
        quad[1].set(cx + r_out * s1, cy - r_out * c1);
        quad[2].set(cx + r_in  * s1, cy - r_in  * c1);
        quad[3].set(cx + r_in  * s0, cy - r_in  * c0);

        const u32 count = clip_below(quad, 4, y_line, clipped);
        if (count >= 3) push_fan(clipped, count, color);
    }

    UIRender->FlushPrimitive();
    UIRender->CacheSetCullMode(IUIRender::cmCCW);
}

} // namespace

void xrr_render_wounded()
{
    PROF_EVENT("xrr::wounded");
    if (!g_pGameLevel) return;

    if (xrr_wounded_local())
    {
        draw_line(HINT_Y_UI, HINT_COLOR,
                  CStringTable().translate("st_xrr_wounded_hint").c_str());
        return;
    }

    const XrrRescueHud hud = xrr_wounded_rescue_hud();
    if (!hud.valid_target) return;

    if (!hud.has_medkit)
    {
        draw_line(PROMPT_Y_UI, NEED_COLOR,
                  CStringTable().translate("st_xrr_rescue_need_medkit").c_str());
        return;
    }

    string256 prompt;
    xr_sprintf(prompt, CStringTable().translate("st_xrr_rescue_hold").c_str(), use_key_name());
    draw_line(PROMPT_Y_UI, PROMPT_COLOR, prompt);

    const float cx    = Device.dwWidth * 0.5f;
    const float cy    = Device.dwHeight * 0.5f;
    const float r_out = Device.dwHeight * RING_RADIUS_FRAC;
    const float r_in  = r_out * (1.f - RING_THICKNESS);

    draw_ring(cx, cy, r_in, r_out, 1.f, TRACK_COLOR);
    draw_ring(cx, cy, r_in, r_out, hud.progress, FILL_COLOR);
}

void xrr_wounded_render_end_session()
{
    xr_delete(s_shader);
}

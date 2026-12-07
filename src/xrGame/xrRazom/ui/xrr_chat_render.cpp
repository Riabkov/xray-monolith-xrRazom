#include "stdafx.h"
#include "pch_script.h"

#include "xrRazom/core/xrr_engine_bridge.h"
#include "xrRazom/net/xrr_net_manager.h"
#include "xrRazom/sync/xrr_chat.h"

#include "ui_base.h"

namespace {

constexpr u32 NICK_COLOR = 0x00ffe060;   // alpha applied per line
constexpr u32 TEXT_COLOR = 0x00e6e6e6;

constexpr u32 MAX_LINES_PASSIVE = 6;
constexpr u32 MAX_LINES_OPEN    = 12;

constexpr u32 LINE_LIFETIME_MS = 12000;
constexpr u32 LINE_FADE_MS     = 2000;

u8 fade_alpha(u32 age_ms)
{
    if (age_ms >= LINE_LIFETIME_MS) return 0;
    const u32 fade_start = LINE_LIFETIME_MS - LINE_FADE_MS;
    if (age_ms <= fade_start) return 255;
    const float fraction = float(LINE_LIFETIME_MS - age_ms) / float(LINE_FADE_MS);
    return u8(fraction * 255.f);
}

inline u32 with_alpha(u32 rgb, u8 alpha) { return (u32(alpha) << 24) | (rgb & 0x00ffffff); }

} // namespace

// Runs in the render slot: never touch GNS or Lua here.
void xrr_render_chat()
{
    PROF_EVENT("xrr::chat");
    xr_vector<XrrChatLine>& lines = xrr_chat_lines();
    if (lines.empty()) return;

    if (!xrr_host() && !xrr_peer()) return;

    // pFontArial14's atlas is uppercase-only.
    CGameFont* pFont = UI().Font().pFontLetterica16Russian;
    if (!pFont) return;
    const float line_h = pFont->GetHeight() * 1.05f;

    const bool open = xrr_chat_input_open();
    const u32  now  = Device.dwTimeGlobal;

    // Keep the 0.60 in step with the edit box `y` in chatbox.xml, which sits just below.
    const float x      = float(Device.dwWidth)  * 0.015f;
    const float bottom = float(Device.dwHeight) * 0.60f;

    const u32    max_shown = open ? MAX_LINES_OPEN : MAX_LINES_PASSIVE;
    const size_t total     = lines.size();
    const size_t start     = (total > max_shown) ? (total - max_shown) : 0;

    xr_vector<size_t> visible;
    for (size_t i = start; i < total; ++i)
    {
        if (!open && (now - lines[i].received_at) >= LINE_LIFETIME_MS)
            continue;
        visible.push_back(i);
    }
    if (visible.empty()) return;

    pFont->SetAligment(CGameFont::alLeft);

    float y = bottom - line_h * float(visible.size());
    for (const size_t idx : visible)
    {
        const XrrChatLine& ln = lines[idx];
        const u8 alpha = open ? 255 : fade_alpha(now - ln.received_at);

        // CGameFont::Out is printf-style: user text always goes through "%s".
        float text_x = x;
        if (!ln.nick.empty())
        {
            pFont->SetColor(with_alpha(NICK_COLOR, alpha));
            pFont->Out(x, y, "%s: ", ln.nick.c_str());

            string256 nick_buf;
            xr_sprintf(nick_buf, "%s: ", ln.nick.c_str());
            text_x += pFont->SizeOf_(nick_buf);
        }

        pFont->SetColor(with_alpha(TEXT_COLOR, alpha));
        pFont->Out(text_x, y, "%s", ln.text.c_str());

        y += line_h;
    }
}

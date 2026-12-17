#pragma once

#include "../sync/xrr_voice.h"

// Shared ADS fade + upward lift for world-projected HUD overlays (nameplates
// and ping tags). Update once per frame at the top of xrr_render_hud().
struct XrrAdsOverlayEffect
{
    float alpha_scale; // 0..1 multiplier on marker opacity
    float lift_px;     // upward screen-pixel shift to clear the reticle
};

void                xrr_hud_update_aim_fade();
XrrAdsOverlayEffect xrr_hud_ads_effect(float left, float top, float right, float bottom);

// Draws teammate nameplates and their inline talker glyphs. Call from the UI
// render phase (CHUDManager::RenderUI) so quads never land under ReShade or in
// the scope's second viewport.
void xrr_render_nameplates();

// A texture id from the HUD texture description and its tint.
struct XrrVoiceGlyph
{
    pcstr texture;
    u32   color;
};

// The party-panel icon and the nameplate marker share it; nullptr shows nothing.
const XrrVoiceGlyph* xrr_voice_talk_glyph(XrrVoiceTalk talk);

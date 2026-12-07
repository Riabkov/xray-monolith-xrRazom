#pragma once

#include "../sync/xrr_voice.h"

// The render path must read this atomic snapshot, never the setting: OnRender
// runs concurrently with the alife secondary thread.
void xrr_nameplates_set_show(bool on);

// The talker markers the nameplate pass collected this frame. Call from the UI
// render phase: a quad drawn in the world pass would land under ReShade and in the
// scope's second viewport.
void xrr_render_nameplate_voice();

// A texture id from the HUD texture description and its tint.
struct XrrVoiceGlyph
{
    pcstr texture;
    u32   color;
};

// The party-panel icon and the nameplate marker share it; nullptr shows nothing.
const XrrVoiceGlyph* xrr_voice_talk_glyph(XrrVoiceTalk talk);

#include "stdafx.h"
#include "pch_script.h"

#include "ui/UIStatic.h"
#include "../core/xrr_lua_call.h"
#include "../sync/xrr_voice.h"
#include "xrr_nameplates.h"

// XrrVoiceIcon: a talker icon that follows the voice state in C++ every frame it is
// updated; Lua only binds it to a player once.

namespace {

const XrrVoiceGlyph GLYPH_DIRECT    = { "ui_xrr_voice_speaker",       0xffffffff };
const XrrVoiceGlyph GLYPH_RADIO     = { "ui_xrr_voice_radio",         0xffffe060 };   // the chat's nick amber
const XrrVoiceGlyph GLYPH_MUTED     = { "ui_xrr_voice_speaker_muted", 0xff6e6e6e };   // the party panel's dead portrait tint
const XrrVoiceGlyph GLYPH_MIC       = { "ui_xrr_voice_mic",           0xff60e060 };
const XrrVoiceGlyph GLYPH_MIC_MUTED = { "ui_xrr_voice_mic",           0xffe04040 };

class CXrrVoiceIcon : public CUIStatic
{
    using inherited = CUIStatic;

    enum class Binding : u8 { None, Peer, Self };

    Binding              m_binding = Binding::None;
    u64                  m_speaker_key = 0;
    const XrrVoiceGlyph* m_shown = nullptr;

public:
    CXrrVoiceIcon()
    {
        // The parent that adopts it through AttachChild deletes it.
        SetAutoDelete(true);
        SetStretchTexture(true);
        TextureOff();
    }

    void SetPeer(pcstr netid)
    {
        m_speaker_key = xrr_str_to_u64(netid);
        m_binding = m_speaker_key ? Binding::Peer : Binding::None;
    }

    void SetSelf() { m_binding = Binding::Self; }

    // Hidden by switching the texture off, never Show(false): a hidden window's
    // Update is skipped, so it could not show itself again.
    void Update() override
    {
        inherited::Update();

        const XrrVoiceGlyph* glyph = nullptr;
        if (m_binding == Binding::Peer)
            glyph = xrr_voice_talk_glyph(xrr_voice_talk_state(m_speaker_key));
        else if (m_binding == Binding::Self)
        {
            const XrrVoiceMic mic = xrr_voice_mic_state();
            glyph = mic == XRR_VMIC_TRANSMITTING ? &GLYPH_MIC
                  : mic == XRR_VMIC_MUTED        ? &GLYPH_MIC_MUTED
                  :                                nullptr;
        }

        if (glyph == m_shown) return;
        m_shown = glyph;
        if (!glyph)
        {
            TextureOff();
            return;
        }
        InitTexture(glyph->texture);
        SetTextureColor(glyph->color);
        TextureOn();
    }
};

} // namespace

const XrrVoiceGlyph* xrr_voice_talk_glyph(XrrVoiceTalk talk)
{
    switch (talk)
    {
    case XRR_VTALK_DIRECT: return &GLYPH_DIRECT;
    case XRR_VTALK_RADIO:  return &GLYPH_RADIO;
    case XRR_VTALK_MUTED:  return &GLYPH_MUTED;
    default:               return nullptr;
    }
}

void xrr_voice_icon_script_register(lua_State* L)
{
    using namespace luabind;
    module(L)
    [
        class_<CXrrVoiceIcon, CUIStatic>("XrrVoiceIcon")
            .def(constructor<>())
            .def("SetPeer", &CXrrVoiceIcon::SetPeer)
            .def("SetSelf", &CXrrVoiceIcon::SetSelf)
    ];
}

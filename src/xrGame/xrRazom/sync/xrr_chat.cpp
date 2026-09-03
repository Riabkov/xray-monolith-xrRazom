#include "stdafx.h"
#include "pch_script.h"

#include "xrr_chat.h"

#include "../core/xrr_buf.h"
#include "../core/xrr_engine_bridge.h"
#include "../core/xrr_lua_call.h"
#include "../net/xrr_net_manager.h"

#include "ai_space.h"               // ai().script_engine().lua()
#include "script_engine.h"
#include "../../xrSound/Sound.h"    // ref_sound

namespace {

// Ring-buffer cap — far more than the overlay ever shows, but a returning peer
// scrolling back through a long session shouldn't grow this unbounded.
constexpr size_t MAX_LINES = 50;

// Outbound text clamp (chars).  w_str already caps at u16, but a sane chat line
// is short; this also bounds the local buffer below.
constexpr size_t MAX_TEXT = 200;

xr_vector<XrrChatLine> s_lines;
bool                   s_input_open = false;

// ── Incoming-message blip ────────────────────────────────────────────────────
// A short PDA beep on the effects bus (auto-obeys the game's sound-volume
// slider).  Only plays on the inbound path (never the sender's own echo), and
// is debounced so a burst of lines doesn't machine-gun.
constexpr pcstr CHAT_SND_PATH   = "device\\pda\\pda_beep_1";
constexpr u32   SND_DEBOUNCE_MS = 150;

ref_sound s_snd;
bool      s_snd_loaded = false;
bool      s_sound_on   = true;     // MCM chat_sound (cached; default on)
u32       s_last_snd   = 0;

void play_recv_blip()
{
    if (!s_sound_on) return;
    const u32 now = Device.dwTimeGlobal;
    if (now - s_last_snd < SND_DEBOUNCE_MS) return;

    if (!s_snd_loaded)
    {
        s_snd.create(CHAT_SND_PATH, st_Effect, sg_SourceType);
        s_snd_loaded = true;       // create once; missing path leaves a null handle
    }
    if (!s_snd._handle()) return;   // missing sound — silent no-op

    // 2D UI blip — no positional attenuation, full volume on the effects bus.
    // (play_at_pos was 3D and a close-range world sound went inaudible.)
    s_last_snd = now;
    s_snd.play(nullptr, sm_2D);
}

void push_line(const char* nick, const char* text)
{
    XrrChatLine line;
    line.nick.assign(nick ? nick : "");
    line.text.assign(text ? text : "");
    line.received_at = Device.dwTimeGlobal;
    s_lines.push_back(std::move(line));
    if (s_lines.size() > MAX_LINES)
        s_lines.erase(s_lines.begin());
}

} // namespace

xr_vector<XrrChatLine>& xrr_chat_lines() { return s_lines; }

void xrr_chat_send(const char* text)
{
    if (!text || !*text) return;

    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active()) return;

    char clamped[MAX_TEXT + 1];
    xr_strcpy(clamped, sizeof(clamped), text);   // truncates safely at MAX_TEXT
    if (!clamped[0]) return;

    const char* nick = mgr->get_nickname();

    // Local echo first — the host relay excludes the originator, so the sender
    // never receives its own line back and would otherwise not see it.
    push_line(nick, clamped);

    XrrWriter w;
    w.w_u64(mgr->is_host() ? 0 : mgr->get_my_snetid());
    w.w_str(nick);
    w.w_str(clamped);
    mgr->route_any_to_any(XrrMsgType::PLAYER_CHAT, w.buf);
}

bool xrr_chat_apply_wire(XrrReader& rd)
{
    rd.r_u64();                          // sender_netid — identity is the nick string
    const XrrStrView nick = rd.r_str();
    const XrrStrView text = rd.r_str();
    if (!rd.good()) return false;

    const xr_string nick_s(nick.ptr, nick.len);
    const xr_string text_s(text.ptr, text.len);
    push_line(nick_s.c_str(), text_s.c_str());
    play_recv_blip();   // inbound only — the sender's own echo never reaches here
    return true;
}

void xrr_chat_set_sound(bool on)       { s_sound_on = on; }
void xrr_chat_set_input_open(bool open) { s_input_open = open; }
bool xrr_chat_input_open()              { return s_input_open; }

void xrr_chat_clear()
{
    s_lines.clear();
    s_input_open = false;
}

void xrr_chat_toggle_input()
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active()) return;   // vanilla key path unchanged

    // Opening the box is UI work — defer to Lua (the CUIScriptWnd lives there).
    // One-way open, not a DLL→Lua→DLL loop: the box's own SendChat is later and
    // user-initiated.
    lua_State* L = ai().script_engine().lua();
    if (L) xrr_lua_call_safe(L, "xrr_open_chat", 0);
}

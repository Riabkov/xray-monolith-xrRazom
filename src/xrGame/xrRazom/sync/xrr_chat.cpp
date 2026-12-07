#include "stdafx.h"
#include "pch_script.h"

#include "xrr_chat.h"

#include "../core/xrr_buf.h"
#include "../core/xrr_engine_bridge.h"
#include "../core/xrr_lifetime.h"
#include "../core/xrr_lua_call.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_send.h"
#include "xrr_voice.h"

#include "ai_space.h"
#include "InventoryOwner.h"
#include "Level.h"
#include "script_engine.h"
#include "string_table.h"
#include "../../xrSound/Sound.h"

namespace {

// Well above what the overlay shows; it only bounds memory.
constexpr size_t MAX_LINES = 50;

// Must cover chatbox.xml's max_symb_count: xr_strcpy faults on overflow, it never truncates.
constexpr size_t MAX_TEXT = 200;

// Unlike tags, chat survives level transitions.
struct ChatSessionState
{
    xr_vector<XrrChatLine> lines;
    bool                   input_open = false;
};
XrrPerSession<ChatSessionState> s_session;

constexpr pcstr CHAT_SND_PATH   = "device\\pda\\pda_beep_1";
constexpr u32   SND_DEBOUNCE_MS = 150;

ref_sound s_snd;
bool      s_snd_loaded = false;
bool      s_sound_on   = true;     // xrr_chat_sound console var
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
    if (!s_snd._handle()) return;

    // 2D on purpose: the 3D play_at_pos variant came out inaudible at close range.
    s_last_snd = now;
    s_snd.play(nullptr, sm_2D);
}

void push_line(const char* nick, const char* text)
{
    XrrChatLine line;
    line.nick.assign(nick ? nick : "");
    line.text.assign(text ? text : "");
    line.received_at = Device.dwTimeGlobal;
    xr_vector<XrrChatLine>& lines = s_session->lines;
    lines.push_back(std::move(line));
    if (lines.size() > MAX_LINES)
        lines.erase(lines.begin());
}

// On a match, rest is what follows the command word.
bool match_command(const char* line, const char* command, const char* & rest)
{
    const size_t len = xr_strlen(command);
    if (_strnicmp(line, command, len) != 0) return false;
    if (line[len] != '\0' && line[len] != ' ') return false;
    rest = line + len;
    return true;
}

// Typed text and avatar names are both in the game's ANSI code page. _stricmp folds
// ASCII only, so a Cyrillic nick must be typed in its own case.
CInventoryOwner* find_player_avatar(const xr_string& nick, u64& speaker_key)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !g_pGameLevel || nick.empty()) return nullptr;

    for (const auto& kv : mgr->dummies().netid_to_id())
    {
        CObject* obj = Level().Objects.net_Find(kv.second);
        CInventoryOwner* owner = obj ? smart_cast<CInventoryOwner*>(obj) : nullptr;
        if (owner && owner->Name() && _stricmp(owner->Name(), nick.c_str()) == 0)
        {
            speaker_key = kv.first;
            return owner;
        }
    }
    return nullptr;
}

void push_feedback(const char* string_id, const char* nick)
{
    string512 line;
    xr_sprintf(line, CStringTable().translate(string_id).c_str(), nick);
    push_line("", line);
}

// "/mute <nick>" and "/unmute <nick>"; true when the line was one of them.
bool run_mute_command(const char* text)
{
    const char* rest = nullptr;
    bool mute = true;
    if (!match_command(text, "/mute", rest))
    {
        if (!match_command(text, "/unmute", rest)) return false;
        mute = false;
    }

    xr_string nick(rest);
    const size_t first = nick.find_first_not_of(" \t");
    nick = first == xr_string::npos ? xr_string() : nick.substr(first, nick.find_last_not_of(" \t") - first + 1);

    u64 speaker_key = 0;
    CInventoryOwner* avatar = find_player_avatar(nick, speaker_key);
    if (!avatar)
    {
        push_feedback("st_xrr_voice_no_such_player", nick.c_str());
        return true;
    }
    xrr_voice_set_muted(speaker_key, mute);
    push_feedback(mute ? "st_xrr_voice_muted" : "st_xrr_voice_unmuted", avatar->Name());
    return true;
}

} // namespace

xr_vector<XrrChatLine>& xrr_chat_lines() { return s_session->lines; }

void xrr_chat_send(const char* text)
{
    if (!text || !*text) return;

    XrrHost* host = xrr_host();
    XrrPeer* peer = host ? nullptr : xrr_peer();
    if (!host && !peer) return;

    char clamped[MAX_TEXT + 1];
    strncpy_s(clamped, sizeof(clamped), text, _TRUNCATE);
    if (!clamped[0]) return;

    if (run_mute_command(clamped)) return;

    const char* nick = (host ? host->net : peer->net).get_nickname();

    // Local echo first: the host relay excludes the originator.
    push_line(nick, clamped);

    XrrWriter writer;
    writer.w_u64(host ? 0 : peer->net.get_my_snetid());
    writer.w_str(nick);
    writer.w_str(clamped);
    if (host)
        xrr_send(*host, XrrMsgType::PLAYER_CHAT, writer.buf);
    else
        xrr_send(*peer, XrrMsgType::PLAYER_CHAT, writer.buf);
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
    play_recv_blip();
    return true;
}

void xrr_chat_set_sound(bool on)       { s_sound_on = on; }

void xrr_chat_release_sound()
{
    if (!s_snd_loaded) return;
    s_snd.destroy();
    s_snd_loaded = false;
}

void xrr_chat_set_input_open(bool open) { s_session->input_open = open; }
bool xrr_chat_input_open()              { return s_session->input_open; }

void xrr_chat_toggle_input()
{
    if (!xrr_host() && !xrr_peer()) return;   // vanilla key path unchanged

    // Not a DLL->Lua->DLL loop: the box's SendChat comes later, user-initiated.
    lua_State* L = ai().script_engine().lua();
    if (L) xrr_lua_call_safe(L, "xrr_open_chat", 0);
}

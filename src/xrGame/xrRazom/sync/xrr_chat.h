#pragma once
#include "xrCore/_stl_extensions.h"     // xr_string, xr_vector

struct XrrReader;

// ── Co-op text chat (PLAYER_CHAT) ────────────────────────────────────────────
//
// A player opens a Lua input box (xrr_chat.script, via the kXRR_CHAT bind), types a line
// and submits; the line appears in the C++ chat overlay (xrr_render_chat) on
// every machine in the session.  Routing matches PLAYER_TAG: the originator
// pushes a local echo and sends; the host applies + re-broadcasts to all peers
// except the sender.  Chat is global — the history survives level transitions
// (no per-level filtering), so it is cleared only at end_session.
//
// All state lives on the main thread: mutations come from the Lua submit
// (XrrPlayers():SendChat) and the RPC dispatch (XrrNetManager::update), reads
// from xrr_render_chat (CHUDManager::RenderUI) — never from the alife secondary
// thread.

struct XrrChatLine
{
    xr_string nick;             // sender display name (carried on the wire)
    xr_string text;             // message body
    u32       received_at{ 0 }; // Device.dwTimeGlobal at push (fade clock)
};

// Live history (oldest → newest) — render-side iteration (main thread only).
xr_vector<XrrChatLine>& xrr_chat_lines();

// Lua → C++: the local player submitted a line.  Pushes a local echo and
// transmits PLAYER_CHAT (host broadcasts to all peers; a peer sends to the host
// which relays to the others).  No-op outside an active session or on empty
// text.  Text is clamped to the wire/sanity limit before sending.
void xrr_chat_send(const char* text);

// Parse + apply an inbound PLAYER_CHAT payload.  Returns false on a malformed
// payload (caller must not relay it).
bool xrr_chat_apply_wire(XrrReader& rd);

// xrr_chat_sound: play a short blip when a chat line arrives from someone else.
// Cached rather than read at the point of use, same as the nameplate and
// net-health flags; pushed from xrr_settings.cpp.
void xrr_chat_set_sound(bool on);

// Lua → render mode flag.  Input box open → the overlay shows the full recent
// history unfaded (you can read context while typing); closed → recent lines
// fade out after their lifetime.
void xrr_chat_set_input_open(bool open);
bool xrr_chat_input_open();

// Drop all history.  Called from end_session (chat is global, so it must NOT be
// cleared on level transition the way tags are).
void xrr_chat_clear();

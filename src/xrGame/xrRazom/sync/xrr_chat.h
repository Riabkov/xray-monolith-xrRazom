#pragma once
#include "xrCore/_stl_extensions.h"

struct XrrReader;

// Co-op text chat (PLAYER_CHAT), routed like PLAYER_TAG. All state is
// main-thread only, never touched from the alife thread.

struct XrrChatLine
{
    xr_string nick;
    xr_string text;
    u32       received_at{ 0 }; // Device.dwTimeGlobal at push (fade clock)
};

// Oldest first.
xr_vector<XrrChatLine>& xrr_chat_lines();

void xrr_chat_send(const char* text);

// Parse + apply an inbound PLAYER_CHAT payload.  Returns false on a malformed
// payload (caller must not relay it).
bool xrr_chat_apply_wire(XrrReader& rd);

void xrr_chat_set_sound(bool on);

// Open shows the full history unfaded; closed lets lines fade out.
void xrr_chat_set_input_open(bool open);
bool xrr_chat_input_open();

// end_session only: unlike tags, chat survives level transitions.
void xrr_chat_clear();

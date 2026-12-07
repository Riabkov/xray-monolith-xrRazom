#pragma once

// Shared only by the voice module's own files. xrr_voice_play.cpp owns the tick and
// the lifecycle hooks and calls the other files' halves through these.

struct XrrHost;
struct XrrPeer;

void xrr_voice_capture_tick(XrrHost& host);
void xrr_voice_capture_tick(XrrPeer& peer);
void xrr_voice_capture_end_session();

void xrr_voice_relay_tick(XrrHost& host);
void xrr_voice_relay_end_session();
void xrr_voice_relay_on_peer_left(u64 netid);

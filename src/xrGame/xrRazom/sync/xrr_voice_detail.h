#pragma once

// Shared only by the voice module's own files. xrr_voice_play.cpp owns the tick and
// the lifecycle hooks and calls the other files' halves through these.

struct XrrHost;
struct XrrPeer;

void xrr_voice_capture_tick(XrrHost& host);
void xrr_voice_capture_tick(XrrPeer& peer);
void xrr_voice_capture_tick_selftest();
void xrr_voice_capture_end_session();

// The self-test's playback slot key; no avatar netid is all ones.
constexpr u64 XRR_VOICE_SELFTEST_KEY = ~u64(0);
void xrr_voice_release_selftest_speaker();

// This machine's own radio interference, 0..1; 0 with the rule off.
void  xrr_voice_interference_tick();
void  xrr_voice_interference_end_session();
float xrr_voice_own_interference();

void xrr_voice_relay_tick(XrrHost& host);
void xrr_voice_relay_end_session();
void xrr_voice_relay_on_peer_left(u64 netid);

#pragma once

// Perf probe, toggled by the console cvar xrr_perf_probe (off by default).
// Main-thread only. Adds what the engine's rs_stats lacks: frame-time stutter
// detection and a logged capture of the engine's frame/think/render timers.

// Call first thing in XrrNetManager::update().
void xrr_probe_frame();

// deferred = messages the dispatch budget pushed to the next frame. A plain
// overwrite: dt lags one frame, so the last record attributes the new stutter.
void xrr_probe_note_inbound(u32 total, const char* top_desc, u32 deferred);

// Per-tick phase zones; a zone may be bracketed more than once per tick.
// begin/end rather than RAII: update() has no early return between them.
enum XrrProbeZoneId
{
    XPZ_DISPATCH = 0,
    XPZ_DRAINS,
    XPZ_POLLS,
    XPZ_CROW,
    XPZ_BROADCAST,
    XPZ_PLAYER_SYNC,
    XPZ_SQUAD,
    XPZ_COUNT
};

void xrr_probe_zone_begin(int zone);
void xrr_probe_zone_end(int zone);

#pragma once

// Engine-facing transport lifecycle hooks over xrr_transport.

void xrr_steam_init();
void xrr_steam_shutdown();
void xrr_steam_tick();      // safe no-op until xrr_steam_init has run
// True only when Steam itself came up, not the standalone GNS fallback.
bool xrr_steam_ready();

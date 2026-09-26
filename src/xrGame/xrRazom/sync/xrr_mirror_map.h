#pragma once

// Peer-side host-ID adoption and its diagnostics: every mirror adopts the host's
// ID at mint, so a wire ID and a local ID are the same number.

// On a peer, host_id when it is free locally (pass it as spawn_item's
// xrr_requested_id); else 0xffff. Probes first: that path asserts on a taken ID.
u16 xrr_adopt_host_id(u32 host_id, const char* what);

// Observational: lets xrr_adopt_host_id report an adopt onto a just-released id.
void xrr_diag_note_released_id(u16 id, bool was_online);

// Per-world-entry teardown: print the ADOPT-OVER-RELEASED census and re-arm.
void xrr_diag_clear_released_ids();

void xrr_adopt_fallback_new_entry();

// A direct net_Find: adoption means the wire id IS the local id.
class CObject;
CObject* xrr_resolve_host_id(u16 host_id);

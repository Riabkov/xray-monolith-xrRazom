#pragma once

struct XrrReader;

// PEER_NPC_USE — a peer's use-press on a live mirrored monster, run on the host.
void xrr_handle_peer_npc_use(XrrReader& rd);

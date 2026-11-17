#pragma once

class XrrNetManager;
struct XrrDown;

// PLAYER_ROSTER: every player's palette colour (CMapMarkManager::palette_color). The host
// is index 0; a peer gets the lowest free index on its first join and keeps it in its
// PeerDb record. The host sends the whole table to every ready peer on each join.

// netid 0 is the host, as in PLAYER_TAG owners. XRR_PALETTE_NONE when unknown.
u8  xrr_player_palette_index(u64 netid);
// ARGB; 0 when unknown.
u32 xrr_player_color(u64 netid);

// Host, from sync_join_all once the peer is ready.
void xrr_player_roster_on_join(XrrNetManager* mgr, u64 netid);
void xrr_player_roster_receive(XrrDown& c);
void xrr_player_roster_reset();

// The other players' map arrows in their colour: on a roster change and on each new arrow.
void xrr_player_roster_tint_arrows(XrrNetManager* mgr);

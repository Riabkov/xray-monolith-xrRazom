#pragma once
#include <steam/steamnetworkingtypes.h>
#include "xrCore/_stl_extensions.h"

struct XrrReader;

// Destroyed-object tracking
void xrr_destroyed_add(u16 object_id);
bool xrr_is_destroyed(u16 object_id);
void xrr_destroyed_clear();
// Id recycled by a new spawn — drop the stale join-replay entry so a late
// joiner never force-destroys the unrelated object the id was re-minted to.
void xrr_destroyed_prune(u16 object_id);

// True while a peer replays a host explosion: Explode() must skip its fragment
// hits and blast wave, which are the host's to deal.
bool xrr_is_peer_explosion();

void xrr_send_join_destroyed_objects(HSteamNetConnection conn, u64 netid);

// Host-released spawn-registry objects: broadcast via STATIC_RELEASED, replayed at join.
void xrr_released_statics_clear();
void xrr_send_join_released_statics(HSteamNetConnection conn, u64 netid);
void xrr_handle_static_released(XrrReader& rd);   // peer side

// STATIC_LIVE_SET: the peer releases statics absent from the host's live spawn-id
// bitset. The main sweep rides LOAD_LEVEL (stash, then apply at world create);
// the RPC is the Phase-B catch-up.
u32  xrr_build_static_live_bitset(xr_vector<u8>& out_bits, u32& out_live);   // returns bit_count, 0 = degenerate
void xrr_send_static_live_set(HSteamNetConnection conn, u64 netid);
void xrr_handle_static_live_set(XrrReader& rd);
void xrr_apply_static_live_set(const u8* bits, u32 bit_count, const char* site);
void xrr_peer_stash_static_live_set(const u8* bits, u32 bit_count);
void xrr_peer_apply_static_live_set();
void xrr_peer_drop_static_live_set();

// Runtime handlers
void xrr_handle_peer_destroyable_hit(XrrReader& rd);
void xrr_handle_destroyable_destroy(XrrReader& rd);
void xrr_handle_explosive_explode(XrrReader& rd);
void xrr_tick_pending_explosions();
void xrr_handle_join_destroyed_objects(XrrReader& rd);

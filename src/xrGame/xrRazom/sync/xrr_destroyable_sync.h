#pragma once
#include <steam/steamnetworkingtypes.h>
#include "xrCore/_stl_extensions.h"

struct XrrReader;
struct XrrUp;

// Destroyed-object tracking
void xrr_destroyed_add(u16 object_id);
void xrr_destroyed_clear();
// Id recycled by a new spawn — drop the stale join-replay entry so a late
// joiner never force-destroys the unrelated object the id was re-minted to.
void xrr_destroyed_prune(u16 object_id);

// True while a peer replays a host explosion: Explode() must skip its fragment
// hits and blast wave, which are the host's to deal.
bool xrr_is_peer_explosion();

void xrr_send_join_destroyed_objects(HSteamNetConnection conn, u64 netid);

// Peer side of STATIC_RELEASED, a host release of a spawn-registry or seed object.
void xrr_handle_static_released(XrrReader& rd);

// Runtime handlers
void xrr_handle_peer_destroyable_hit(XrrUp& c);
void xrr_handle_destroyable_destroy(XrrReader& rd);
void xrr_handle_explosive_explode(XrrReader& rd);
void xrr_tick_pending_explosions();
void xrr_handle_join_destroyed_objects(XrrReader& rd);

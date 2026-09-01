#pragma once
#include "xrr_item_snapshot.h"

// Peer-to-peer "Send To" inventory gift — RMB context-menu feature.
//
// Wire path (ITEM_INTENT GIVE):
//   1. Source side captures XrrItemSnapshot, marks the item id as in-flight
//      via xrr_mark_send_to_peer_transfer, then destroys it locally.
//   2. The OnItemDrop bridge fires during destruction; the suppression check
//      below skips the drop world-spawn channel.  ITEM_INTENT REMOVE still
//      fires from the alife-release bridge so host's PeerDb drops the entry
//      naturally.
//   3. Source sends the gift to host (or directly to target if source
//      is host).  Host either consumes locally (target == 0 || target ==
//      own snetid) or relays unchanged to the target peer's connection.
//   4. Recipient spawns the item into Actor()->inventory() via the shared
//      helper, then applies the snapshot.

// True for ~2 s after xrr_mark_send_to_peer_transfer marked item_id.
// Read by xrr_on_actor_item_drop to skip the world-spawn channel.
bool xrr_is_send_to_peer_transfer(u16 item_id);

// Stamps item_id so the next OnItemDrop bridge call treats it as "in-flight
// to peer" instead of "drop to ground".  Caller invokes immediately before
// the alife-release / GE_DESTROY that empties the actor's inventory slot.
void xrr_mark_send_to_peer_transfer(u16 item_id);

// Spawns a fresh item into Actor()->inventory() and applies `snap` (including
// snap's per-item se_object blob, via xrr_defer_item_props). Used by the
// dispatcher when target is the local actor (host or peer). Returns false on
// failure (no actor, no alife, snap.section empty, spawn rejected).
// out_id, when given, receives the resulting local entity id on success.
bool xrr_spawn_gift_into_actor(const XrrItemSnapshot& snap, u16* out_id = nullptr);

// Spawn a fresh default item of `section` into the local actor's inventory via
// the same working client-spawn (xrr_spawn_item_with_snapshot with the real
// actor id). The Bar gladiator arena uses this to deliver the match loadout on
// the PEER: the vanilla bar_arena_teleport loadout uses alife_create(...,AC_ID),
// which errors on a client ("alife():object invalid id specified" — clients
// can't allocate a-life ids). Lua: xrr_spawn_actor_item(section).
//
// Returns the spawned entity id, or -1 on failure. Lua callers must test
// `~= -1`, not truthiness: 0 is a valid id AND truthy in Lua. The id is what
// lets the peer-side alife_create_item shim (xrr_patch_client) hand back a real
// server object the way vanilla does.
int xrr_spawn_section_into_actor(const char* section);

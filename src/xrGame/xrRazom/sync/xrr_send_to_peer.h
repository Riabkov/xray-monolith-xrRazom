#pragma once
#include "xrr_item_snapshot.h"

// "Send To" gift, recipient side: the one shared entity moves between avatars
// under the same id. A section-only gift (item id 0xFFFF) is spawned fresh.

// True for ~2 s after xrr_mark_send_to_peer_transfer: the drop bridge skips the
// world-spawn channel while the reparent takes the item out of the actor.
bool xrr_is_send_to_peer_transfer(u16 item_id);
void xrr_mark_send_to_peer_transfer(u16 item_id);

// An id ITEM_MOVE already re-parented here is refreshed from `snap`; any other,
// or 0xFFFF, is spawned into Actor()->inventory(). out_id gets the local id.
bool xrr_spawn_gift_into_actor(const XrrItemSnapshot& snap, u16* out_id = nullptr);

// For a peer, where alife_create(..., AC_ID) can't allocate an id (Lua:
// xrr_spawn_actor_item). Returns the id or -1; Lua callers must test `~= -1`.
int xrr_spawn_section_into_actor(const char* section);

#pragma once
#include "xrr_item_facts.h"

// The peer's apply side of the item-fact channel. Ids are the host's on both
// machines, so a copy that cannot take a fact is kept rather than replaced.

struct XrrReader;
struct XrrDown;
class  CGameObject;

void xrr_handle_item_spawn(XrrReader& rd);
void xrr_handle_item_move(XrrReader& rd);
void xrr_handle_item_remove(XrrDown& down);
void xrr_handle_item_state(XrrReader& rd);

// ITEM_MOVE's apply, for a host-stated move that comes inside another message
// (GIVE). An in-flight copy is parked and retried, as for ITEM_MOVE.
void xrr_apply_host_move(u16 item_id, u16 dest, const XrrItemPlacement& pl);

// For an item already online whose pose no fact carries. Applies the anti-sink lift.
void xrr_queue_world_item_fixup(u16 id, const Fvector& pos, const Fvector& angle);

// Peer: sets / clears XRR_ROW_* client-only state, applied once the copy is online.
void xrr_queue_client_flags(u16 id, u8 set, u8 clear);

// A spawn into a holder that cannot take it yet: re-asked every frame until it lands
// or times out. parent_wire is undecoded (the actor sentinels are decoded per try).
void xrr_park_parented_spawn(u16 item_id, const XrrItemSnapshot& snap, u16 parent_wire);

// The host's NPC bolt ends with its holder's online and frees its id: drop the
// peer's copy, live or still parked, at the host's offline or release of the holder.
void xrr_release_bolts_of(u16 holder_id);

// Returns 0xFFFF when the fact reached neither a link nor a spawn. The caller owns
// xrr_defer_item_props.
u16 xrr_place_ground_item(const XrrItemSnapshot& snap, const XrrItemPlacement& pl);

// Refuses anything but a free-standing item: a raw host id may name an unrelated entity.
void xrr_release_ground_item_copy(u16 id);

void xrr_item_facts_peer_tick();
void xrr_item_facts_peer_end_level(const char* reason);

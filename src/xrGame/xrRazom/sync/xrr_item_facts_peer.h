#pragma once
#include "xrr_item_facts.h"

// The peer's apply side of the item-fact channel. Ids are the host's on both
// machines, so a copy that cannot take a fact is kept rather than replaced.

struct XrrReader;
class  CGameObject;

void xrr_handle_item_spawn(XrrReader& rd);
void xrr_handle_item_move(XrrReader& rd);
void xrr_handle_item_remove(XrrReader& rd);
void xrr_handle_item_state(XrrReader& rd);

// For an item already online whose pose no fact carries. Applies the anti-sink lift.
void xrr_queue_world_item_fixup(u16 local_id, const Fvector& pos, const Fvector& angle);

// Returns 0xFFFF when the fact reached neither a link nor a spawn. The caller owns
// xrr_defer_item_props. join_bulk defers the online past precache and never moves a
// parented copy.
u16 xrr_place_ground_item(const XrrItemSnapshot& snap, const XrrItemPlacement& pl,
                          bool join_bulk);

// Refuses anything but a free-standing item: a raw host id may name an unrelated entity.
void xrr_release_ground_item_copy(u16 local_id);

void xrr_item_facts_peer_tick();
void xrr_item_facts_peer_clear(const char* reason);

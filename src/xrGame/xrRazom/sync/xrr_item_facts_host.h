#pragma once
#include "xrr_item_facts.h"

// The host's emit side of the item-fact channel: the seams that notice
// something happened to an item entity, and the writers that state it. Every
// entry point here is a no-op off-host, outside a session, or with no world.

// Engine seams

void xrr_on_world_item_reject(u16 item_id, u16 parent_id);

// Fires BEFORE ID_Parent becomes new_parent; the item still reads free-standing.
void xrr_on_world_item_taken(u16 item_id, u16 new_parent);

void xrr_on_world_item_offline(u16 item_id);

// parent_at_destroy is the PRE-destroy parent: the engine rejects the item from
// its holder first, so the entity's own ID_Parent always reads 0xffff here.
void xrr_on_world_item_destroy(u16 item_id, u16 parent_at_destroy);

void xrr_on_item_created_in_parent(u16 item_id, u16 parent_id);

// Module seams

void xrr_on_world_item_online(u16 item_id);

// Creation-seam entries this parent gained THIS frame; accurate before the items' CObjects exist.
u32 xrr_creations_pending_for_parent(u16 parent_id);

// Any frame's: true until every creation into this parent has been stated or dropped.
bool xrr_has_pending_creations(u16 parent_id);

// `parent_id` is the ORIGINAL parent: the Lua binding fires before the unparenting.
void xrr_on_host_alife_item_release(u16 item_id, u16 parent_id);

// Callers own the "is this ours to announce?" filtering.
void xrr_on_container_item_arrived(u16 container_id, u16 item_id);

void xrr_broadcast_item_state(u16 item_id, u16 field_mask, u32 exclude_conn = 0);

// Sends `src` as received, never re-read from the entity: the host's capture would
// name none of the peer's m_data entries and wipe them on every other machine.
void xrr_forward_item_state(u16 item_id, u16 field_mask, const XrrItemSnapshot& src,
                            u32 exclude_conn);

// A sender-scoped entry is popped by the next emitter for the id, which excludes
// that sender. `spawn_only` (conn 0) swallows only the duplicate ITEM_SPAWN.
void xrr_suppress_world_item(u16 item_id, u32 sender_conn_or_zero = 0,
                             bool spawn_only = false);

// While open, destroying an avatar-held item is stated as CONSUME: the one path
// that destroys a player's item with no recourse.
void xrr_arm_quest_consume_window();

// For the join bulk

bool xrr_item_rides_world_channel(CSE_Abstract* se);

// The caller has already encoded a parent of 0 as XRR_PARENT_HOST_ACTOR.
void xrr_write_item_spawn(XrrWriter& w, CSE_Abstract* se, u16 parent_wire);

bool xrr_item_is_fixed(u16 id);

// Eager box loot

void xrr_mark_box_pending_loot(u16 box_id);
void xrr_tick_pending_box_loot();

// Lifecycle
void xrr_item_facts_host_tick();
void xrr_item_facts_host_clear(const char* reason);

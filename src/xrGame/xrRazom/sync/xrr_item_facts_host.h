#pragma once
#include "xrr_item_facts.h"

struct XrrHost;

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

// For a joiner, after its creature rows: the holder's children the rows cannot carry
// (unregistered or unsaved, such as the NPC bolt) went to the session's peers only as
// creation facts. Sent as those facts.
void xrr_send_unrowed_children_to(u64 netid, u16 holder_id);

// Module seams

void xrr_on_world_item_online(u16 item_id);

// Creations into this parent not yet announced: this frame's creation-seam entries plus
// queued rows. Accurate before the items' CObjects exist.
u32 xrr_creations_pending_for_parent(u16 parent_id);

// Any frame's: true until every creation into this parent has been stated or dropped.
bool xrr_has_pending_creations(u16 parent_id);

// `parent_id` is the ORIGINAL parent: the Lua binding fires before the unparenting.
void xrr_on_host_alife_item_release(u16 item_id, u16 parent_id);

// Callers own the "is this ours to announce?" filtering.
void xrr_on_container_item_arrived(u16 container_id, u16 item_id);

void xrr_broadcast_item_state(u16 item_id, u16 field_mask, u32 exclude_conn = 0);

// An intent named an item the host does not hold where the sender thinks: the sender
// alone gets the item's truth, a MOVE to where it is or a RETIRE of its copy.
// Contention is not this: the mover's own broadcast already reaches the sender.
void xrr_restate_item_to_sender(u16 item_id, pcstr wire_section, u32 sender_conn, pcstr seam);

// Sends `src` as received, never re-read from the entity: the host's capture would
// name none of the peer's m_data entries and wipe them on every other machine.
void xrr_forward_item_state(u16 item_id, u16 field_mask, const XrrItemSnapshot& src,
                            u32 exclude_conn);

// A sender-scoped entry is popped by the next emitter for the id, which excludes
// that sender. `spawn_only` (conn 0) swallows only the duplicate ITEM_SPAWN.
void xrr_suppress_world_item(u16 item_id, u32 sender_conn_or_zero = 0,
                             bool spawn_only = false);

// For a creation row, the item's existence announcement: false when it is announced
// elsewhere, else pops the peer to leave out (0 = none).
bool xrr_world_item_route(u16 item_id, u32& exclude_conn);

// Host: a creation row's XRR_ROW_* flags, read off the live object.
u8 xrr_creation_row_flags(u16 id);

// While open, destroying an avatar-held item is stated as CONSUME: the one path
// that destroys a player's item with no recourse.
void xrr_arm_quest_consume_window();

// For the join bulk

bool xrr_item_rides_world_channel(CSE_Abstract* se);

// One rule for spawn and state, so the two never disagree. A transient item is
// withheld anywhere (the host's own would churn through every peer's copy of its
// avatar); a cform-less one only on the ground, where AI vision crashes on it.
bool xrr_item_withheld_from_peers(pcstr section, u16 parent);

// The caller has already encoded a parent of 0 as XRR_PARENT_HOST_ACTOR.
void xrr_write_item_spawn(XrrWriter& writer, CSE_Abstract* se, u16 parent_wire);

bool xrr_item_is_fixed(u16 id);

// Lifecycle
void xrr_item_facts_host_tick(XrrHost& host_ref);
void xrr_item_facts_host_end_level(const char* reason);

#pragma once

// Possession primitives. An item in the shared world is one host-id entity from
// mint to genuine destruction; possession changes are parent transfers of that
// entity through the vanilla event pipeline, never destroy + re-mint.
// Host-only except xrr_move_item, the peer-side counterpart of xrr_transfer_item.

class CSE_Abstract;
class CInventoryItem;
struct XrrItemSnapshot;
struct PeerPlayerData;
struct PeerInventoryItem;
struct XrrReader;
struct XrrWriter;

// Owns flCanSave: FALSE into an avatar, TRUE anywhere else. `fact_exclude_conn`
// is a sender that already predicted the move; 0 tells everyone.
bool xrr_transfer_item(u16 item_id, u16 new_parent, const Fvector* world_pos,
                       const XrrItemSnapshot* refresh,
                       u32 world_lvid = u32(-1), u16 world_gvid = u16(-1),
                       u32 fact_exclude_conn = 0);

// Runs host Lua xrr_on_peer_item_take first; every refusal check is the caller's.
bool xrr_peer_take_item(u16 item_id, u16 avatar_id, u32 fact_exclude_conn = 0);

// Peer counterpart of xrr_transfer_item. Anything but Applied changes nothing,
// except a Refused whose log line says the move did not land after the detach.
enum class XrrMoveResult : u8
{
    Applied,
    NoOp,      // already true of the server entity
    InFlight,  // online, CObject still in the net queue — ask again next frame
    Refused,   // logged its own reason
};
// `host_stated`: a host-authored fact, the only kind allowed out of our own actor.
XrrMoveResult xrr_move_item(u32 host_item_id, u32 dest_host_id,
                            const Fvector* world_pos,
                            u32 world_lvid = u32(-1), u16 world_gvid = u16(-1),
                            bool host_stated = false);

// Tells the drop bridge that a host-stated detach from our own actor is no drop.
bool xrr_verb_is_moving_own_item(u16 local_id);

// True while xrr_move_item dispatches its engine events: routing seams must let
// the fact reach the local engine, and mutation seams must not report it back.
bool xrr_verb_applying();

// Peer: an id is in flight from a routed intent's send until an ITEM_MOVE /
// ITEM_REMOVE fact clears it, or 5 s pass (a refused intent gets no answer).
void xrr_intent_mark_inflight(u16 item_id);
bool xrr_intent_inflight(u16 item_id);
void xrr_intent_clear_inflight(u16 item_id);
void xrr_intent_clear_all_inflight();

// nullptr for a taken id, never a fresh mint; the caller runs xrr_defer_item_props.
CSE_Abstract* xrr_promote_leased_id(u16 id, const XrrItemSnapshot& snap,
                                    const Fvector& pos, u32 lvid, u16 gvid,
                                    u16 parent_id = u16(-1));

// For an id the sender's avatar does not hold: when it already names a live
// `section` entity, retires the sender's phantom copy and returns true.
bool xrr_retire_phantom_intent(u16 item_id, pcstr section, u32 sender_conn, pcstr seam);

// Host, ITEM_INTENT ADD for an item the peer made in its own inventory: kept at
// the peer's id or not promoted at all.
bool xrr_promote_peer_item_into_avatar(u64 netid, u16 avatar_id, u16 item_id,
                                       const XrrItemSnapshot& snap);

// Count, never act: this must not grow into arbitration or a claim registry —
// the CSE parent IS the claim.
void xrr_note_possession_contended(const char* channel, u16 item_id, pcstr section,
                                   u16 want_parent, u16 have_parent);

// Logs, then resets, every counter.
void xrr_dump_possession_telemetry(const char* tag);

// Avatar real inventory

void xrr_note_peer_frontier(u64 netid, u32 frontier_block);

// 0 = none recorded yet.
u32 xrr_peer_frontier_block(u64 netid);

// Host, world-create send: each PeerDb entry keeps its recorded id where it can,
// else is re-keyed onto a fresh mint. 0 means no bundle may be written.
u32 xrr_serve_peer_gear_ids(u64 netid, PeerPlayerData& pd);

// Before the CLIENT_READY lease grant, so the grant cannot mint a recorded id.
u32 xrr_reserve_recorded_gear_ids(u64 netid);

// Needs the avatar online; an id the loaded world owns stays PeerDb-only.
u32 xrr_materialize_avatar_inventory(u64 netid, u16 avatar_id, PeerPlayerData& pd);

// Frees only unnamed marks: the rest outlive the session so solo play cannot mint them.
void xrr_drop_all_gear_reservations();

// Session end: pending entries hold session ids that the next session recycles.
void xrr_possession_clear_pending();

// First at every alife load: forget the marks, never free them — they belong to
// the replaced generator, and vfFreeID does not bounds-check in Release.
void xrr_forget_gear_reservations();

// After every alife load, solo included: departed characters keep their ids on purpose.
void xrr_reserve_gear_ids_after_load();

// After the avatar's destroy and lease free, while the nick still resolves.
void xrr_reserve_gear_ids_at_disconnect(u64 netid);

u32 xrr_gear_reserve_floor();

void xrr_queue_avatar_materialize(u64 netid, u16 avatar_id);

// Self-expiring; true while a materialized inventory's client objects are queued.
bool xrr_avatar_gear_pending(u16 avatar_id);

// false when `avatar_id` no longer holds it; `reason` is telemetry only.
bool xrr_destroy_avatar_item(u16 avatar_id, u16 item_id, u8 reason);

// Addressed by the avatar: Process_event_destroy clears ID_Parent before the
// release hook runs, so the hook cannot find the owning peer.
void xrr_forget_avatar_item_by_avatar(u16 avatar_id, u16 item_id);

// Mirrors Lua IsItem("multiuse", sec): sections vanilla counts in uses.
bool xrr_section_is_multiuse(pcstr section);

// A mod's use-animation prop (FDDA's items_anm_dummy): a copy outliving its
// animation has no cform, and the first AI to see it crashes in Feel::Vision::o_new.
bool xrr_section_is_anim_prop(pcstr section);

// Machine-local everywhere: vanilla persists the player's bolt via m_data, so a
// peer's bolt id names an unrelated entity on the host.
bool xrr_section_is_bolt(pcstr section);

// Host: in uses for a multiuse section, instances otherwise. Returns the units
// taken: more than `want` when an instance cannot be split, less when short.
u16 xrr_consume_party_section(pcstr section, u16 want);

// `section`, when given, must match too: a diverged id names some other item.
bool xrr_avatar_holds_item(u16 avatar_id, u16 item_id, pcstr section = nullptr);

void xrr_mutate_avatar_item(u16 avatar_id, u16 item_id, u16 field_mask,
                            const PeerInventoryItem& diff);

// InvFieldMask wire codec, shared by ITEM_INTENT MUTATE and ITEM_STATE.
bool xrr_read_inv_fields(XrrReader& rd, u16 field_mask, PeerInventoryItem& out);
void xrr_write_inv_fields(XrrWriter& w, u16 field_mask, const XrrItemSnapshot& src);

void xrr_merge_inv_fields(u16 field_mask, const PeerInventoryItem& diff,
                          XrrItemSnapshot& snap);

// SE_DATA counts only when both snapshots captured a blob.
u16 xrr_inv_fields_diff(const XrrItemSnapshot& before, const XrrItemSnapshot& after);

// Writes the CSE (what a save and net_Spawn read) and, when given, the live object.
void xrr_apply_item_refresh(CSE_Abstract* se, CInventoryItem* itm,
                            const XrrItemSnapshot& snap);

// Peer: never re-parents — parentage is xrr_move_item's alone.
bool xrr_apply_item_state(u16 item_id, u16 field_mask, const PeerInventoryItem& diff);

// Host: an item leaving a DEAD avatar may be corpse loot, so its PeerDb entry
// goes — decided a frame later, since rejoin's GE_DESTROY raises the same reject.
void xrr_note_avatar_item_reject(u16 item_id, u16 parent_id);
void xrr_tick_possession();

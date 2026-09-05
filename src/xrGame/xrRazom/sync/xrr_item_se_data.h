#pragma once
#include "xrCore/_stl_extensions.h"   // xr_vector

struct XrrWriter;
struct XrrReader;

// ── Per-item Lua-side state rider ────────────────────────────────────────────
// Per-item state that lives only in Lua and only in the local save, carried so
// it survives the respawn-under-a-new-id every cross-machine transfer performs.
// Two families, one blob:
//   se_object[id]      — the whole sub-table, minus a strip-list. Generic: any
//                        mod key rides with no per-feature code.
//   m_data[key][id]    — DECLARED keys only (xrr_item_mdata.script), gathered
//                        under the reserved "m_data" key as a table of the
//                        present entries. That set is COMPLETE, so a declared
//                        key missing from it is a delete — the only one the
//                        additive apply paths can express.
//
// Wire form: u16 count, then [pstor_lua_str(key)][pstor_value(value)]*. The
// count is always present, so the field is self-delimiting.

// Re-store each key under new_item_id. Needs alife_object(new_item_id) to
// exist, which holds right after spawn, before the online object materialises.
// new_item_id == u16(-1) drains without applying.
void xrr_read_item_se_data(XrrReader& rd, u16 new_item_id);

// REPLACE: drop se_object[id]'s data keys first, so a key the sender deleted
// dies here — re-storing the survivors can never express that. The table itself
// and its "name" survive, because mod binders index it unguarded.
void xrr_apply_se_blob_replace(XrrReader& rd, u16 id);

// The blob as opaque bytes, for carriers that move it whole (XrrItemSnapshot,
// PeerDb sidecar, restore bundle). Empty when the item has nothing to state.
xr_vector<u8> xrr_capture_item_se_blob(u16 item_id);

// crc32 over the blob's SHAPE: its keys, strings, booleans and table sizes, but
// not the magnitude of any number a key maps to. Two captures that differ only
// in how far a mod's running scalar has drifted hash alike, which is what lets
// a change gate tell state the receiver cannot re-derive from mere drift.
// 0 for an empty blob. A blob that does not parse falls back to a crc over the
// whole thing, which degrades the gate to byte equality rather than to silence.
u32 xrr_se_blob_shape_crc(const xr_vector<u8>& blob);

// Whether se_save_var would reach a live se_object table. A seed applied at
// world-create can land before it does, and would write into a state the save
// load then replaces — so that path queues blobs and polls this. Cheap per tick.
bool xrr_se_data_ready();

// Host: whether a capture would carry the declared m_data set — true once the
// Lua module has primed the current m_data table, or when nothing is declared.
// A join served before that states no set, and the peer's post-join baseline
// seeds silently, so its riders would stay missing until the host next touched
// each item. CLIENT_READY is held on it — for at most 30 s, after which it
// reads true with a log line. True with no module loaded.
bool xrr_item_mdata_ready();

// True while xrr_read_item_se_data is re-storing REMOTE state. The se_save_var
// wrap's dirty-mark asks and drops: what a peer/host just sent must not be
// voiced back at it.
bool xrr_se_apply_in_progress();

// Mint the item's parts table if it has none, by running the game's own
// evaluator. Only the owner may, and only at a LOOK — vanilla's own lazy
// semantics, and the only moment the item's condition is settled. Deliberately
// not part of capture: the fresh-corpse loot broadcast fires while
// death_manager's condition is still landing, and parts mods that freeze their
// first roll would keep a permanently pristine weapon.
void xrr_mint_parts_on_look(u16 item_id);

// Flag-gated blob field: w_u8(has) [w_u16(len) bytes]?
void xrr_write_se_blob_field(XrrWriter& w, const xr_vector<u8>& blob);
bool xrr_read_se_blob_field(XrrReader& rd, xr_vector<u8>& out);   // false on overrun

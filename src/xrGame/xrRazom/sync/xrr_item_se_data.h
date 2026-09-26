#pragma once
#include "xrCore/_stl_extensions.h"

struct XrrWriter;
struct XrrReader;

// Per-item Lua-side state carried across the respawn-under-a-new-id every
// cross-machine transfer performs: se_object[id] minus a strip-list, plus the
// DECLARED m_data[key][id] keys (xrr_item_mdata.script), where a declared key
// missing from the set is a delete. Wire: u16 count, then [key][pstor_value]*.

// u16(-1) drains without applying. Needs alife_object(new_item_id) to exist.
void xrr_read_item_se_data(XrrReader& rd, u16 new_item_id);

// Drops se_object[id]'s data keys first, so a key the sender deleted dies here.
void xrr_apply_se_blob_replace(XrrReader& rd, u16 id);

// Empty when the item has nothing to state.
xr_vector<u8> xrr_capture_item_se_blob(u16 item_id);

// crc32 over the blob's SHAPE, not number magnitudes, so a mod's running-scalar
// drift hashes alike. An unparseable blob falls back to a whole-blob crc.
u32 xrr_se_blob_shape_crc(const xr_vector<u8>& blob);

// A seed applied at world-create can land before se_object exists; it polls this.
bool xrr_se_data_ready();

// Host: whether a capture would carry the declared m_data set. CLIENT_READY
// waits on it; after 30 s it reads true and the join goes without riders.
bool xrr_item_mdata_ready();

// Set while re-storing REMOTE state, so the se_save_var dirty-mark wrap does
// not voice it back at the sender.
bool xrr_se_apply_in_progress();

// The owner mints a missing parts table at a LOOK, as vanilla does lazily, and
// receivers take it off the wire. Not part of capture: a capture can run before
// anything has looked.
void xrr_mint_parts_on_look(u16 item_id);

// w_u8(has) [w_u16(len) bytes]?
void xrr_write_se_blob_field(XrrWriter& w, const xr_vector<u8>& blob);
bool xrr_read_se_blob_field(XrrReader& rd, xr_vector<u8>& out);   // false on overrun

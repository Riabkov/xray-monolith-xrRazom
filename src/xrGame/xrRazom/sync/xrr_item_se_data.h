#pragma once
#include "xrCore/_stl_extensions.h"

struct XrrWriter;
struct XrrReader;

// Per-item Lua-side state that travels with an item between machines:
// se_object[id] minus a strip-list, plus the
// DECLARED m_data[key][id] keys (xrr_item_mdata.script), where a declared key
// missing from the set is a delete. Wire: u16 count, then [key][pstor_value]*.

// Which halves of a blob an apply stores. The a-life build takes the se half only: mod
// m_data hooks must not run inside it; its m_data half follows once the world is live.
enum class XrrSeHalves : u8 { Whole, SeOnly, MdataOnly };

// u16(-1) drains without applying. Needs alife_object(new_item_id) to exist. For an
// item the se half replaces: a key the blob lacks is removed. With the m_data half,
// the item is handed to Lua xrr_raise_item_data_applied, which announces it once both
// halves are readable.
void xrr_read_item_se_data(XrrReader& rd, u16 new_item_id, XrrSeHalves halves = XrrSeHalves::Whole);

// Drops se_object[id]'s data keys first, so a key the sender deleted dies here.
void xrr_apply_se_blob_replace(XrrReader& rd, u16 id);

// Empty when the item has nothing to state. for_cut: a world cut, which can run
// inside the host's save load, before the m_data prime.
xr_vector<u8> xrr_capture_item_se_blob(u16 item_id, bool for_cut = false);

// A capture before this machine's m_data prime carries no m_data pair, which states nothing.
bool xrr_se_blob_states_mdata(const xr_vector<u8>& blob);

// A stored blob updated from one without the pair keeps the stored pair.
void xrr_se_blob_keep_mdata(xr_vector<u8>& incoming, const xr_vector<u8>& stored);

// crc32 over the blob's SHAPE, not number magnitudes, so a mod's running-scalar
// drift hashes alike. An unparseable blob falls back to a whole-blob crc.
u32 xrr_se_blob_shape_crc(const xr_vector<u8>& blob);

// Polled by everything that stores remote se data outside a live world: the build's
// deferred riders, queued SE_MUTATEs, the mint on look.
bool xrr_se_data_ready();

// Host: whether a capture would carry the declared m_data set. CLIENT_READY
// waits on it; after 30 s it reads true and the join goes without riders.
bool xrr_item_mdata_ready();

// Set while re-storing REMOTE state, so the se_save_var dirty-mark wrap does
// not voice it back at the sender.
bool xrr_se_apply_in_progress();

// Lua's bracket for the item notices it held back until its m_data prime.
void xrr_se_apply_enter();
void xrr_se_apply_leave();

// The owner mints a missing parts table at a LOOK, as vanilla does lazily, and
// receivers take it off the wire. Not part of capture: a capture can run before
// anything has looked.
void xrr_mint_parts_on_look(u16 item_id);

// w_u8(has) [w_u16(len) bytes]?
void xrr_write_se_blob_field(XrrWriter& writer, const xr_vector<u8>& blob);
bool xrr_read_se_blob_field(XrrReader& rd, xr_vector<u8>& out);   // false on overrun

#pragma once
#include <steam/steamnetworkingtypes.h>

struct XrrReader;
struct XrrWriter;

// The host's object registry as save rows (Spawn_Write + UPDATE_Write, parent
// first) plus the se_object sidecar and the rows' client flags and scope sections
// (u16 id + xrr_host_row_write_flags, only where either is set),
// compressed whole and sent ahead of WORLD_CREATE as WORLD_ROWS sub-actions, by
// leading u16 sentinel.
static constexpr u16 XRR_ROWS_BEGIN = 0xFFFF;   // u8 codec, u8 rtc9 dictionary present
static constexpr u16 XRR_ROWS_CHUNK = 0xFFFC;   // u16 index + packed bytes
static constexpr u16 XRR_ROWS_END   = 0xFFFB;   // u16 chunks, u32 packed_len, u32 packed_crc, u32 raw_len, u32 raw_crc

enum XrrRowsCodec : u8
{
    // rtc is the default: ~30x faster to compress on the host frame, ~17% larger.
    XRR_ROWS_RTC  = 0,   // LZO1X-1, the save's codec
    XRR_ROWS_RTC9 = 1,   // LZO1X-999, vanilla's network codec
    // No PPMd: xrCore's is the 32-bit var.H (UNIT_SIZE 12 for 4-byte pointers)
    // and corrupts its own heap on x64.
};

// Dev-only, host: the world-row codec (XrrRowsCodec), and one chunk index the
// next cut skips (-1 = none), for the incomplete-cut test.
extern int g_xrr_rows_codec;
extern int g_xrr_rows_drop_chunk;

// Host: one cut for one peer. False after a failed send, which has already
// closed the connection: nothing more may go to it.
bool xrr_world_rows_send(HSteamNetConnection conn, u64 netid);

// Host: after WORLD_CREATE has gone out. Frees the cut unless a batch holds it.
void xrr_world_rows_cut_done();

// Host: a creature's online-edge rows: u16 n, its own row (client_data stripped, no
// se blob), then its inventory parent-first by the save walk's rule. refresh_children:
// the children are live, so their client_data is re-saved into the row and their
// client flags written (the bulk).
class CSE_ALifeDynamicObject;
u16 xrr_write_creature_rows(XrrWriter& writer, CSE_ALifeDynamicObject* root, bool refresh_children);

// Host: one row entry (xrr_host_row_read's format) as the object stands, no se blob, flags 0.
void xrr_write_row_entry(XrrWriter& writer, CSE_ALifeDynamicObject* se);

// Host: the cut's root filter (the actor, creatures, squads, and the classes another
// channel builds). Creation rows share it, so a peer holds the same set either way.
bool xrr_world_rows_skips_root(CSE_ALifeDynamicObject* se);

// Host: a parentless object the cut and the creation rows carry. Exactly its complement
// still needs an online-edge announcement (debris, unsaved and redundant objects).
bool xrr_rows_carry_root(CSE_ALifeDynamicObject* se);

// Host: a newly created object and its contents: u16 n, then rows parent-first by the
// cut's rule, each live one re-saved first. 0 and nothing written when the top turns
// out unsaveable.
u16 xrr_write_creation_rows(XrrWriter& writer, CSE_ALifeDynamicObject* top);

// Host: cuts inside the scope reuse the first. Only around a per-peer loop that
// cannot change the registry between peers.
struct XrrWorldRowsBatch
{
    XrrWorldRowsBatch();
    ~XrrWorldRowsBatch();
};

// The peer's owned-row and kept-data sets.
void xrr_world_rows_end_session();

// Peer, inside the build window: registers the host's rows.
void xrr_peer_build_rows();

// Peer: a parentless non-item the last build registered from a host row. Such an
// entity is the host's, like any static; the set lives across cross-level reloads.
bool xrr_world_rows_peer_owns(u16 id);
// Peer: the same for one a creation row registered after the build.
void xrr_world_rows_note_owned(u16 id, const shared_str& section);
// Peer: an id leaving the registry; ids recycle.
void xrr_world_rows_forget(u16 id);
// Peer: an item moved before it ever came online. Its cut-era client_data would
// override the move's pose and state when it does.
void xrr_world_rows_drop_kept_data(u16 id);

namespace xrr
{
namespace worldrows
{
// Peer: one WORLD_ROWS message, past its type byte. Pure C++: the await step
// calls it before the game VM exists. recv_ms is its GetTickCount() arrival.
void peer_handle(XrrReader& rd, u32 recv_ms);

void peer_reset(pcstr why);
// A boot that builds a world: its WORLD_CREATE must follow a complete cut.
void peer_arm_expected();
void peer_note_world_create();

// A verified cut is held for the build.
bool peer_rows_ok();
// This boot builds a world from a cut.
bool peer_rows_expected();
// This boot builds a world and its cut is absent or failed.
bool peer_rows_missing();
// The current world was built from a cut; false after a reload of the peer's own save.
bool peer_built_from_rows();
}
}

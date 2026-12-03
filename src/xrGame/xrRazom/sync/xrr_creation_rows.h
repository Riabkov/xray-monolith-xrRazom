#pragma once

struct XrrReader;
struct XrrWeaponRecord;
class  CSE_ALifeDynamicObject;

// Per-row client-only state a row's CSE does not hold.
enum : u8
{
    XRR_ROW_FIXED    = 0x01,   // a ground item with every physics element Fix()-ed
    XRR_ROW_ATTACHED = 0x02,   // bone-attached by its stalker owner (a head torch)
    // A live weapon off its default fire mode or in grenade mode; the modes are the
    // row's record fields, which net_Spawn never reads.
    XRR_ROW_MODES    = 0x04,
    // Wire only: the weapon's scope section follows the flags byte (xrr_host_row_write_flags).
    XRR_ROW_SCOPE    = 0x08,
};

// Peer: a row's flags and scope section, applied once its copy is online (the section
// through xrr_queue_scope_section). Replaces, never merges: a recycled id must not
// inherit the last tenant's bits.
void xrr_queue_row_flags(u16 id, u8 flags, const xr_string& scope_section, const XrrWeaponRecord* modes = nullptr);

// Objects the host creates mid-session reach peers as rows, at creation and on any
// level: the peer holds the host's non-creature registry and onlines it itself.
// The register seam records {id, section}; a main-thread drain writes each finished
// root with its contents as a WORLD_FIXTURE DELTA entry: u16 n_rows + rows.

// Host: forgets a pending creation released before the drain. Ids recycle.
void xrr_creation_rows_forget(u16 id);

// Host: the id's row has not gone out yet, so no peer has heard of it.
bool xrr_creation_rows_pending(u16 id);

// Host: queued rows for items now under `parent_id` (a restock not yet announced).
u32 xrr_creation_rows_pending_in(u16 parent_id);

// Host: a creature's online edge already wrote its subtree.
void xrr_creation_rows_forget_subtree(CSE_ALifeDynamicObject* root);

// Host, main thread, before the tick's other world broadcasts.
void xrr_creation_rows_host_tick();

namespace xrr
{
namespace creationrows
{
// Peer: a DELTA payload, past its sentinel.
void peer_handle(XrrReader& rd);

// Peer: a parked entry for `id` must not land once the host released it.
void peer_forget(u16 id);

// Peer: a row for `id` arrived and still waits, so a fact naming it should too.
bool peer_parked(u16 id);

// Peer: keeps an ITEM_STATE for an id whose row waits, replayed once the row lands.
// False when no row waits for it, or when its own object is here and stays: the
// caller applies it now, after this replays the id's held states.
bool peer_hold_item_state(u16 id, const u8* payload, size_t size);

void peer_drop_pending();

void peer_tick();
}
}

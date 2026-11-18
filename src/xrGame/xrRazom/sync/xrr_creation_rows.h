#pragma once

struct XrrReader;
class  CSE_ALifeDynamicObject;

// Per-row client-only state a row's CSE does not hold.
enum : u8
{
    XRR_ROW_FIXED    = 0x01,   // a ground item with every physics element Fix()-ed
    XRR_ROW_ATTACHED = 0x02,   // bone-attached by its stalker owner (a head torch)
};

// Objects the host creates mid-session reach peers as rows, at creation and on any
// level: the peer holds the host's non-creature registry and onlines it itself.
// The register seam records {id, section}; a main-thread drain writes each finished
// root with its contents as a WORLD_FIXTURE DELTA entry: u16 n_rows + rows + u8 flags each.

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

void peer_drop_pending();

void peer_tick();
}
}

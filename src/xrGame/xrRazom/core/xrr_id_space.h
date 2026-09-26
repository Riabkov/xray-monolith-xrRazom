#pragma once
#include "xrCore/_stl_extensions.h"

// Shared ID space: the host leases batches of its own generator's ids to each
// peer, so a peer-side fresh mint can never collide with a host id. Plus
// occupancy and fresh-mint telemetry.

namespace xrr
{
namespace idspace
{
    void log_high_water(const char* tag);

    // Live non-creature spawn-registry statics; host minus peer ≈ ghost statics.
    void log_static_census(const char* tag);

    // Peer fresh-mint census

    // Dumps anything counted since the last reset before clearing.
    void reset_mint_stats(const char* reason);

    void dump_mint_stats(const char* tag);

    // Host-leased ID pool

    // The initial grant alone must cover a join drain: a refill requested
    // during it rides the same reliable FIFO and lands only after the drain.
    constexpr u32 LEASE_INITIAL = 512;

    // Frees netid's previous lease first; count is clamped to the free capacity
    // at or above frontier_block.
    void host_grant_lease(u64 netid, u32 frontier_block, u32 count);

    // Returned for LOAD_LEVEL to carry instead of sent: the grant must reach the
    // peer before its world goes live, which no separately sent RPC guarantees.
    u32 host_mint_lease_inline(u64 netid, u32 frontier_hint, u32 count,
                               xr_vector<u16>& out_ids);

    bool host_has_lease(u64 netid);

    void host_refill_lease(u64 netid, u32 count);

    void host_free_lease(u64 netid);
    void host_free_all_leases();

    // After a world load. An id the loaded world already owns is dropped from the record.
    void host_reserve_lease_records_after_load();

    // The generator can mint up to 65534, i.e. onto the wire's per-receiver
    // sentinels. Call at session start and after each load (new generator).
    void host_reserve_wire_sentinels(pcstr when);

    // Call on every save load: the watermark describes one world.
    void host_reset_static_watermark();

    // Possession primitives

    // 0 when no lease contains id.
    u64 host_lease_owner_of(u16 id);

    // Removes id WITHOUT FreeID: the caller is turning the reservation into a real entity.
    void host_lease_consume(u64 netid, u16 id);

    // Minted above max(outstanding leases, frontier_hint) so the peer's adopt
    // probe succeeds; frontier_hint covers mints made before this join's lease
    // exists. u16(-1) only when there is no server.
    u16 host_mint_possession_id(u32 frontier_hint = 0);

    void peer_apply_lease_grant(const u16* ids, u32 count);

    // Held until the world it belongs to exists: on receipt the generator still
    // belongs to the world being torn down. Apply before the peer's first update.
    void peer_stash_lease(const u16* ids, u32 count);
    void peer_apply_stashed_lease();
    void peer_drop_stashed_lease();   // session end

    // Undrawn ids are FreeID'd back only into the generator the pool was granted
    // against: vfFreeID is unchecked, and freeing into a rebuilt one corrupts the heap.
    void peer_clear_lease_pool(const char* reason);

    // Call once per rebuilt world (CLevel::net_start2); a kept-alive world must not bump it.
    void peer_note_world_built();

    // Diagnostic only.
    bool peer_pool_holds(u16 id);

    // The bootstrap frontier captured once per world lineage, not the live
    // used_block_top, which ratchets upward as leased ids enter the peer's saves.
    u32 peer_virgin_frontier_block();

    // A fresh new game marks the capture pending; a save reload keeps the lineage's value.
    void peer_on_world_created(bool loaded_from_save);
    // Must run before any adopted host id enters the generator, or those count
    // as peer-local allocation and push the reported frontier upward.
    void peer_capture_frontier(const char* tag = "peer world-ready");

}
}

// Peer, live session: pop one leased id. 0xffff when inactive or empty; the
// caller then falls through to the vanilla fresh mint.
u16 xrr_lease_draw();

struct XrrReader;
void xrr_handle_id_lease_grant(XrrReader& rd);    // peer
// sender_conn is the authenticated identity; the payload netid is only a claim.
void xrr_handle_id_lease_refill(XrrReader& rd, u32 sender_conn);   // host

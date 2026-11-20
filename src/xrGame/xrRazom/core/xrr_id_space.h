#pragma once
#include "xrCore/_stl_extensions.h"

// Shared ID space: the host leases batches of its own generator's ids to each
// peer, so a peer-side fresh mint can never collide with a host id. Plus
// occupancy telemetry.

namespace xrr
{
namespace idspace
{
    void log_high_water(const char* tag);

    // Host-leased ID pool

    // The first grant must cover a world entry's own mints: a refill asked for
    // meanwhile rides the reliable lane behind the join bulk.
    constexpr u32 LEASE_INITIAL = 512;

    // Frees netid's previous lease first; count is clamped to the generator's
    // free capacity.
    void host_grant_lease(u64 netid, u32 count);

    // Returned for WORLD_CREATE's head to carry instead of sent: the grant must reach the
    // peer before its world goes live, which no separately sent RPC guarantees.
    u32 host_mint_lease_inline(u64 netid, u32 count, xr_vector<u16>& out_ids);

    bool host_has_lease(u64 netid);

    void host_refill_lease(u64 netid, u32 count);

    void host_free_lease(u64 netid);
    void host_free_all_leases();

    // Before the loaded world's first fresh mint. An id a saved entity already
    // owns is dropped from the record.
    void host_reserve_lease_records_after_load();

    // Silent while every leased id is still reserved in the generator.
    void host_audit_lease_records(pcstr when);

    // The generator can mint up to 65534, i.e. onto the wire's per-receiver
    // sentinels. Call at session start and for each rebuilt generator.
    void host_reserve_wire_sentinels(pcstr when);

    // Possession primitives

    // 0 when no lease contains id.
    u64 host_lease_owner_of(u16 id);

    // Removes id WITHOUT FreeID: the caller is turning the reservation into a real entity.
    void host_lease_consume(u64 netid, u16 id);

    // A reservation in the host generator. u16(-1) when there is no server or
    // the generator is exhausted.
    u16 host_mint_possession_id();

    void peer_apply_lease_grant(const u16* ids, u32 count);

    // Held until the world it belongs to exists: on receipt the generator still
    // belongs to the world being torn down. Apply before the peer's first update.
    // Refused when the await step already took this boot's lease out of the queue:
    // the build applied it, and a second stash would grant the same ids twice.
    void peer_stash_lease(const u16* ids, u32 count);
    // The await step's copy, from the WORLD_CREATE still queued.
    void peer_stash_queued_lease(const u16* ids, u32 count);
    void peer_apply_stashed_lease();
    void peer_drop_stashed_lease();   // session end

    // Undrawn ids are FreeID'd back only into the generator the pool was granted
    // against: vfFreeID is unchecked, and freeing into a rebuilt one corrupts the heap.
    void peer_clear_lease_pool(const char* reason);

    // Once per world, through peer_prepare_world_ids; a kept-alive world must not bump it.
    void peer_note_world_built();

    bool peer_pool_holds(u16 id);

    // The host minted an id it had leased to us: drop it from the pool so the
    // unload's pool FreeID cannot free it a second time under its new owner.
    void peer_pool_withdraw(u16 id);

    // Bump the generation, then apply the stashed lease, once per world.
    void peer_prepare_world_ids(const char* tag);
    void peer_reset_world_ids_latch();

}
}

// Peer, live session: pop one leased id. 0xffff when inactive or empty; the
// caller then falls through to the vanilla fresh mint.
u16 xrr_lease_draw();

struct XrrReader;
struct XrrUp;
void xrr_handle_id_lease_grant(XrrReader& rd);    // peer
// The sending connection is the identity; the payload netid is only a claim.
void xrr_handle_id_lease_refill(XrrUp& up);

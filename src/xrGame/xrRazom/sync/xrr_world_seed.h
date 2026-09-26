#pragma once
#include <steam/steamnetworkingtypes.h>

struct XrrReader;
class  CSE_Abstract;

// Static world seed — host-authoritative replication of script-created world
// fixtures (mod-seeded stashes / anomaly zones / cars / level changers) into
// the peer's own a-life registry, ahead of LOAD_LEVEL, applied at world-create.

// A parentless runtime-minted fixture a peer's own world build can't produce.
// Host: selects seed cargo. Peer: the world-object channel's "seed-owned" test.
bool xrr_is_static_world_seed_se(CSE_Abstract* se);

bool xrr_is_break_spawn_debris(CSE_Abstract* se);

// Must be sent immediately before LOAD_LEVEL on the same connection, so the
// peer holds the full seed before it builds the world.
void xrr_send_world_seed(HSteamNetConnection conn, u64 netid);

// One fixture the host created mid-session; peers apply it on arrival.
void xrr_send_world_seed_delta(CSE_Abstract* se);

// Called from the se_save_var wrap: the se_object store is a Lua table the
// engine never sees.
void xrr_mark_se_object_dirty(u16 id);

// Drops the id from the set of fixtures peers already hold. Mandatory on
// destroy: ids recycle, and a stale entry suppresses the next tenant's delta.
void xrr_world_seed_forget(u16 id);

// Session end only, not on level change: ids are global.
void xrr_world_seed_clear();

namespace xrr
{
namespace worldseed
{
void peer_stash_chunk(XrrReader& rd);

// Called at world-create right after idspace::peer_apply_stashed_lease; two
// seams call it and the first one wins.
void peer_apply_stashed_seed();

void peer_drop_stashed_seed();

// Called from STATIC_RELEASED for every id, even ones with no local entity,
// or the retry resurrects the fixture once the ghost sweep frees the id.
void forget_pending_retry(u16 id);

// Same rule for a parked mutation: it must not land on the id's next tenant.
void forget_pending_mutation(u16 id);

// Peer: flushes deferred se_object blobs and drains queued mutations.
// Host: flushes the se_save_var dirty set.
void tick();
}
}

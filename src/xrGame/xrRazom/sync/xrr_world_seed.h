#pragma once
#include <steam/steamnetworkingtypes.h>

struct XrrReader;
struct XrrHost;
class  CSE_Abstract;
class  CSE_ALifeDynamicObject;

// World fixtures: parentless non-item world objects. The host's world cut
// carries them all; this module owns WORLD_FIXTURE: creation rows (DELTA, written
// and applied by xrr_creation_rows) and se_object state (SE_MUTATE).
static constexpr u16 XRR_FIXTURE_DELTA = 0xFFFE;

// A parentless saveable runtime fixture that no other channel owns.
bool xrr_is_static_world_seed_se(CSE_Abstract* se);

// A parentless world object no other channel owns (not an item, creature, squad or
// debris; not the actor or an avatar). all.spawn statics included.
bool xrr_is_world_fixture_se(CSE_Abstract* se);

bool xrr_is_break_spawn_debris(CSE_Abstract* se);

// Called from the se_save_var wrap: the se_object store is a Lua table the
// engine never sees.
void xrr_mark_se_object_dirty(u16 id);

// Drops the id's se_object mutation state. Mandatory on destroy: ids recycle, and a
// stale crc suppresses the next tenant's first mutation.
void xrr_world_seed_forget(u16 id);

// The squad-row host sets, cleared under their lock. Host state only, empty on a peer.
void xrr_world_seed_end_world();

namespace xrr
{
namespace worldseed
{
// Peer: one WORLD_FIXTURE message, past its type byte.
void peer_handle_fixture(XrrReader& rd);

// Peer: drops the pending blobs, deltas and mutations of an abandoned world.
void peer_drop_pending();

// A build's item blob, stored once xrr_se_data_ready().
void defer_blob(u16 id, xr_vector<u8>&& blob);

// A later blob stating the item's m_data set supersedes the build's.
void forget_pending_blob(u16 id);

// Called from STATIC_RELEASED for every id, even ones with no local entity: a
// parked mutation must not land on the id's next tenant.
void forget_pending_mutation(u16 id);

// Peer: the world has been past precache long enough for a creation to light up.
bool peer_settled();

// Applies creation rows, flushes deferred blobs, drains mutations.
void peer_tick();

// Flushes the se_save_var dirty set.
void host_tick(XrrHost& host);
}
}

#pragma once
#include "../core/xrr_buf.h"

class OnlineBulkAccumulator;
struct XrrHost;

// Squads as host rows. The host sends a squad's row at its online, offline and
// membership edges while a peer holds its members (XRR_ONLINE_SQUAD entries on the
// online messages); the peer holds the record at the host's id, pinned, its members
// linked rather than registered, and deleted only by STATIC_RELEASED.
namespace xrr
{
namespace squadrows
{
// Host, main thread: sends the squads the seam marked since the last flush.
void host_flush(XrrHost& host);

// Host, join bulk: every online squad, after the creatures. Returns the count.
u32 host_add_join_bulk(OnlineBulkAccumulator& bulk);

// Host: an entry went out for the squad, so a peer may hold it until its release.
bool host_held(u16 id);

// Host: a released id; ids recycle.
void host_forget(u16 id);

// Peer: one entry past its kind byte. False: the stream is unreadable from here on.
bool peer_apply(XrrReader& rd);

// Peer: a creature record registered; links it into a held squad whose row lists it.
void peer_member_registered(u16 id);

// Peer: retries rows whose id was still being freed.
void peer_tick();

// Peer: an id leaving the registry, as a squad or as a listed member; also drops a
// parked row.
void peer_forget(u16 id);

// End of a world: the locked host sets. Empty on a peer.
void host_clear();

// Session end: the peer's row bookkeeping. Empty on the host.
void peer_clear();

// A peer's new world: both halves.
void clear();
}
}

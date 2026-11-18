#pragma once
#include <steam/steamnetworkingtypes.h>

struct XrrReader;
struct XrrHost;
struct XrrPeer;

// Host-authoritative copy of every stalker squad on all peers: the host scan-diffs
// its a-life squads into UPSERT/MOVE/REMOVE deltas, and each peer anchors a map spot
// to the commander's mirror, or else to an inert beacon se-object that CMapLocation
// draws like a vanilla offline squad.
namespace XrrSquadSync
{
    void host_update(XrrHost& host);
    void peer_update(XrrPeer& peer);

    // Session end: removes the peer's spots and beacons; the registry and the host's
    // last-sent state are session state.
    void end_session();

    // The peer's next join then gets a full snapshot instead of a catch-up.
    void on_peer_disconnected(u64 netid);

    // Full snapshot on first join; a level-transition re-join gets only the
    // deltas it missed.
    void emit_join_bulk(HSteamNetConnection conn, u64 netid);

    void recv_join_chunk(XrrReader& rd);
    void recv_delta(XrrReader& rd);

    // Level transition: beacons and spots die with the old level. Drops their ids
    // but keeps the registry for the delta resync.
    void invalidate_local_anchors();

    // Peer: host_id is a squad's or its commander's srv id. Returns the commander
    // mirror or an on-demand beacon, u16(-1) when unknown, and keeps that beacon
    // alive for the task riding it.
    u16 anchor_for_host_id(u32 host_id);

    // Host: true for a tracked squad's or its commander's srv id.
    bool host_id_is_squad(u32 host_id);

    // Peer: true while the registry holds this squad srv id.
    bool is_tracked_squad(u16 squad_id);
}

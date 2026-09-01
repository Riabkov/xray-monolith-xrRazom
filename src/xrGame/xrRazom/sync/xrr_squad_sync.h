#pragma once
#include <steam/steamnetworkingtypes.h>

struct XrrReader;

// Squad registry sync — host-authoritative mirror of every stalker squad (id,
// faction, commander, graph position) on all peers. The host scan-diffs its
// a-life squad set and broadcasts UPSERT / MOVE / REMOVE deltas; each peer draws
// its own map spots from its registry copy, anchored to the commander's mirror
// when one exists, otherwise to an inert offline "beacon" se-object the registry
// keeps positioned — which unmodified CMapLocation renders exactly as vanilla
// renders an offline squad.
namespace XrrSquadSync
{
    // Per-frame tick — called from XrrNetManager::update(). Host: scan-diff +
    // broadcast (2 s cadence). Peer: render tick (500 ms cadence). Gates
    // itself on session/alife state; cheap no-op otherwise.
    void update();

    // Session end — drop all state (host last-sent set + bulk-sent peers,
    // peer registry + spots + beacons).
    void clear();

    // Host: a peer disconnected — forget its bulk-sent flag so a reconnect
    // gets a fresh full snapshot.
    void on_peer_disconnected(u64 netid);

    // Host → joining peer: full registry snapshot (chunked UPSERT records on
    // JOIN_SQUAD_REGISTRY). Sent ONCE per connected peer — a level-transition
    // re-join skips it (the peer's registry survives transitions; the delta
    // stream keeps it current).
    void emit_join_bulk(HSteamNetConnection conn, u64 netid);

    // Peer: one JOIN_SQUAD_REGISTRY chunk — [u16 count] × UPSERT entries.
    void recv_join_chunk(XrrReader& rd);

    // Peer: SQUAD_REGISTRY delta — [u8 sub] + per-sub payload.
    void recv_delta(XrrReader& rd);

    // Peer: level transition — the old level's a-life (and with it every
    // beacon + map spot) is being torn down; drop local anchor state but KEEP
    // the registry entries (delta-only resync after transition).
    void invalidate_local_anchors();

    // Peer: task-anchor lookup for quest markers on squads. Given a squad's srv
    // id or its commander's, returns the local anchor — the commander's mirror
    // when online, else an on-demand beacon — and stamps a task-reference time so
    // render()'s not-shown path keeps that beacon alive while a task rides it.
    // u16(-1) when host_id is not a registry squad, and always on the host.
    u16 anchor_for_host_id(u32 host_id);

    // Host: true when host_id is a tracked squad's srv id or its commander's
    // srv id. Used by the task drift-rebroadcast gate (squad targets are
    // tracked peer-side through the registry, so drift sends are redundant).
    bool host_id_is_squad(u32 host_id);
}

#pragma once

#include <steam/steamnetworkingtypes.h>

struct XrrReader;
struct XrrUp;
struct XrrDown;
struct PeerPlayerData;
struct XrrHost;

// Relations and goodwill between host NPCs and a peer's proxy.

// game_relations.ENEMIES / FRIENDS.
constexpr int XRR_FACTION_ENEMIES = -1000;
constexpr int XRR_FACTION_FRIENDS =  1000;

// Vanilla game_relations.is_factions_enemies / is_factions_friends: false for an
// empty, "none" or unknown community.
bool xrr_factions_enemies(pcstr a, pcstr b);
bool xrr_factions_friends(pcstr a, pcstr b);

// Every community (0 where unset) plus NPCs' personal goodwill. The avatar
// holds the peer's canonical value; the peer's actor is a display copy.
void xrr_send_relation_sync(u16 proxy_id);

// For the per-hit path: each send sweeps Level().Objects, so the leading edge
// sends and hits inside the 250 ms window collapse into one flush.
void xrr_request_relation_sync(u16 proxy_id);
void xrr_relation_sync_flush_tick(XrrHost& host);
// Session end: the throttle slots are keyed by the ending session's proxy ids.
void xrr_relation_sync_reset();

void xrr_handle_relation_sync(XrrDown& c);

// Push one late-online stalker's effective personal goodwill to every peer's
// proxy: the proxy-spawn RELATION_SYNC only covers NPCs already online.
void xrr_send_npc_goodwill_on_online(u16 npc_id);

// COMMUNITY_RELATIONS: host -> peer c2c-matrix sync. Snapshot per peer at
// proxy spawn; deltas ride xrr_on_community_relation_set on every host change.
void xrr_send_community_relations_snapshot(u64 peer_netid);
void xrr_handle_community_relations(XrrReader& rd);

void xrr_handle_npc_community_change(XrrReader& rd);

// Host: carries a proxy's goodwill through PeerPlayerData from release/save to
// the next spawned proxy id.
void xrr_snapshot_proxy_relations(u16 proxy_id, PeerPlayerData& pd);
void xrr_restore_proxy_relations(u16 new_proxy_id, const PeerPlayerData& pd);

// A peer's community-goodwill write toward its own actor. Shared goes onto the
// host actor (and from there to every peer); own goes to the sender alone.
void xrr_handle_peer_goodwill(XrrUp& c);

// The peer's crosshair colour comes from mirror->actor data on the PEER, while
// the attack decision is the HOST's npc->proxy attitude; this logs the host half.
void xrr_debug_log_npc_attitude(u16 npc_id, u16 proxy_id);

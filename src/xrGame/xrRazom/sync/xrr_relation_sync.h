#pragma once

class XrrReader;
struct PeerPlayerData;

// Relations and goodwill between host NPCs and a peer's proxy: the host-side
// snapshot/restore across a proxy's lifetime, the RELATION_SYNC push that gives
// the peer a matching crosshair, the community-relations matrix and mid-session
// NPC faction swaps. Disguise (which writes the same community field, but as a
// runtime overlay) is its own module — sync/xrr_disguise_sync.h.

// Host-side: send the proxy's community goodwill to the owning peer (goodwill is
// host-authoritative — combat cascade + quest rewards land on the proxy).
void xrr_send_relation_sync(u16 proxy_id);

// Coalesced wrapper for the per-hit path (the send is an O(Level().Objects)
// sweep — full-auto fire must not pay it per bullet). Leading edge sends
// immediately; hits inside the 250 ms window collapse into one deferred send
// flushed by xrr_relation_sync_flush_tick (XrrNetManager::update, host side).
void xrr_request_relation_sync(u16 proxy_id);
void xrr_relation_sync_flush_tick();

// Peer-side: apply community goodwill to local actor. No longer carries rank/rep.
void xrr_handle_relation_sync(XrrReader& rd);

// Host-side: push one late-online stalker's effective personal goodwill toward
// every connected peer's proxy (RELATION_SYNC wire, empty community section).
// The proxy-spawn RELATION_SYNC covers only NPCs online at that moment; without
// this edge an NPC coming online later never reaches the peer's crosshair.
void xrr_send_npc_goodwill_on_online(u16 npc_id);

// COMMUNITY_RELATIONS: host → peer c2c-matrix sync (see xrr_net_rpc.h).
// Snapshot is sent per peer at proxy spawn; deltas ride the
// xrr_on_community_relation_set bridge hook on every host-side change.
void xrr_send_community_relations_snapshot(u64 peer_netid);
void xrr_handle_community_relations(XrrReader& rd);

// NPC_COMMUNITY_CHANGE (peer-side): apply a host NPC's mid-session community
// swap onto the local mirror + its CSE (see xrr_net_rpc.h).
void xrr_handle_npc_community_change(XrrReader& rd);

// Host-side: capture a proxy's per-actor community-goodwill overlay + NPCs' personal
// goodwill toward it into PeerPlayerData (on release / save), and re-apply it onto a
// freshly-spawned proxy id (on spawn). Rank/rep are NOT snapshotted here — PEER_PROGRESS
// owns those in PeerDb. Both are host-only relation-registry operations.
void xrr_snapshot_proxy_relations(u16 proxy_id, PeerPlayerData& pd);
void xrr_restore_proxy_relations(u16 new_proxy_id, const PeerPlayerData& pd);

// Apply a quest-reward community-goodwill blob ("comm:delta,comm:delta") onto
// every connected peer's proxy (the canonical goodwill store) and push each down.
void xrr_proxy_apply_quest_goodwill(pcstr gw_blob);

// ── [rel-dbg] host-side relation diagnostics ─────────────────────────────────
// The peer's crosshair colour is computed on the PEER from mirror→actor data,
// while the attack decision is the HOST's npc→proxy attitude — when they
// disagree, this log exposes the host half.

// Log the npc→proxy attitude breakdown (personal / community-goodwill / c2c /
// rank+rep residual) — the exact sum the engine's enemy evaluation uses. Throttled
// per (npc, proxy) pair; called on NPC-hits-proxy — a permanent canary since NPCs
// shooting a proxy the sum says they shouldn't is exactly the bug class this subsystem keeps growing.
void xrr_debug_log_npc_attitude(u16 npc_id, u16 proxy_id);

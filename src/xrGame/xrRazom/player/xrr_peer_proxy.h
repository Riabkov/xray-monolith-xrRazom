#pragma once

class XrrNetManager;

// Host-side peer-avatar lifecycle, the join-time bulk emit, and the host
// actor's peer-facing id.

void xrr_proxy_emit_join_sync_to(XrrNetManager* mgr, u64 peer_netid);

void xrr_proxy_spawn(XrrNetManager* mgr, u64 peer_netid, pcstr nickname, pcstr visual,
                     pcstr faction, pcstr weapon_section, u8 active_slot,
                     float x, float y, float z, u32 lvid, u32 gvid);
void xrr_proxy_release(XrrNetManager* mgr, u64 peer_netid);

// The host actor's peer-facing id is a generator reservation that is dropped,
// never freed: freeing it across a rebuilt generator is unchecked-vfFreeID heap corruption.
void xrr_proxy_drop_host_actor_wire_id(const char* reason);

// Peer side: which registered avatar is the host's. 0 = not known yet.
u32 xrr_proxy_host_avatar_host_id(const XrrNetManager* mgr);

// Call before the sidecar is serialized so a mid-session save is current.
void xrr_proxy_snapshot_all_relations(XrrNetManager* mgr);

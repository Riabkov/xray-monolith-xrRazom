#pragma once

class XrrNetManager;

// Host-side peer-proxy lifecycle, the join-time bulk emit, and the two id
// questions that go with them. All defined in player/xrr_peer_proxy.cpp. None
// is a member: what they need of the manager, a public accessor already
// reaches — and the wire-id drop needs none of it.

// Join-time bulk: walks Level().Objects, sends ALIFE_ONLINE_BULK + per-stalker
// CONTAINER_SNAPSHOT kind=Npc (full list) to a single peer. Replaces Lua
// emit_online_entities_to_peer and send_inventories_to_peer. Called from
// Lua OnClientReady.
void xrr_proxy_emit_join_sync_to(XrrNetManager* mgr, u64 peer_netid);

// Spawn / release the peer's host-side avatar (proxy stalker). Replaces the
// alife_create + RegisterPlayerDummy + RegisterProxySpawnWeapon + SendPlayerSyncFull
// sequence formerly in Lua OnClientReady, and the alife_release + SendEntityReleased
// + ReleasePlayerDummy sequence in OnPlayerDisconnected.
void xrr_proxy_spawn(XrrNetManager* mgr, u64 peer_netid, pcstr nickname, pcstr visual,
                     pcstr faction, pcstr weapon_section, u8 active_slot,
                     float x, float y, float z, u32 lvid, u32 gvid);
void xrr_proxy_release(XrrNetManager* mgr, u64 peer_netid);

// The host actor's peer-facing id is a bounded generator reservation, dropped
// and never freed: freeing one across a rebuilt generator is unchecked-vfFreeID
// heap corruption. The mint has a single in-TU caller and stays a static there;
// only the drop is reached from elsewhere (the alife-load seam, session end).
void xrr_proxy_drop_host_actor_wire_id(const char* reason);

// The peer-side counterpart: WHICH registered avatar is the host's. Since the
// host's id is minted (not fixed), agreement between the dummy registry's
// owner_netid and the bulk header's inbound_source_netid is what "this is the
// host's avatar" means. 0 = "not yet", never a real id.
u32 xrr_proxy_host_avatar_host_id(const XrrNetManager* mgr);

// Host-side: snapshot every live proxy's reputation/rank/goodwill into PeerDb.
// Called before the sidecar is serialized so a mid-session save is current.
void xrr_proxy_snapshot_all_relations(XrrNetManager* mgr);

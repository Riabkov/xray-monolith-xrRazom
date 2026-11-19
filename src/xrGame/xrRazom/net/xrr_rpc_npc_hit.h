#pragma once

// The hit relays the peer avatar calls; the engine's hit hooks are in the bridge.

struct SHit;

// Call before the invulnerability gate: the proxy stays immune, the peer takes the hit.
void xrr_relay_npc_hit_to_peer(u16 proxy_id, const SHit& hit);

void xrr_send_peer_actor_hit(u16 target_id, const SHit& hit);

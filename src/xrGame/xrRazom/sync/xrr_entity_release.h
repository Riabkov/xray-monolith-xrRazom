#pragma once

// Online-safe teardown. Never call CALifeSimulator::release() on a possibly-online
// entity instead: it frees the id while the live CObject keeps running on it.
void xrr_release_entity(u16 id);

// Destroy a client object: through GE_DESTROY while its server entity exists,
// locally (detach, hide, setDestroy) for an orphan without one.
void xrr_destroy_client_object(u16 id);

// The alife registry first, then xrServer's entity table: live non-alife items
// (the spawn_supplies NPC bolt) have no registry entry.
class CSE_Abstract;
CSE_Abstract* xrr_server_entity(u16 id);

// Peer: true when `id` belongs to the host rather than this machine. False
// outside a peer session, so it doubles as the session gate.
bool xrr_is_host_owned_entity(u16 id);

// True when xrRazom initiated a destroy for `id` this frame or the previous one:
// a deferred broadcast can land a frame after the inline reject.
bool xrr_release_in_flight(u16 id);

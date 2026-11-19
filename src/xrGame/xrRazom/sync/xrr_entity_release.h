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

// Arms the peer's alife() create gate, xrr_client_alife_create_blocked.
void xrr_set_client_alife_create_gate(bool armed);

// True when xrRazom initiated a destroy for `id` this frame or the previous one.
// Only for what xrr_server_entity_lost cannot see: a parent still inside its own
// destroy cascade, or a new occupant registered at an id just released.
bool xrr_release_in_flight(u16 id);

// No client object, live or queued for destruction, holds `id` or a child id of its
// a-life record. An online over such an object is refused by net_Spawn.
bool xrr_client_slots_clear(u16 id);

// net_Find, minus an object being destroyed: getDestroy is set only when the queued
// GE_DESTROY is processed, so a released one is caught by xrr_server_entity_lost.
class CObject;
CObject* xrr_live_object(u16 id);

// This peer's actor (id 0 included) or an item directly in its inventory. Never a
// squatter: own items are peer-authoritative and sit on leased ids.
bool xrr_is_own_actor_or_item(u16 id, const CSE_Abstract* se);

// Peer: the host just minted `id` for a `wire_section` entity, so a different local
// entity at it is stale and released. true = released or already in flight, retry
// the fact; false = kept (our actor, our inventory, a mirror or an avatar).
bool xrr_release_squatter(u16 id, const char* wire_section, const char* site);

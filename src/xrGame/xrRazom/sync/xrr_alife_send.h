#pragma once

class XrrNetManager;

// A-Life entity mirroring, host -> peer: the writers other modules call.

// Peers despawn the mirror silently (a death is NPC_DIED); the entity's NPC flags are forgotten.
void xrr_alife_send_entity_released(XrrNetManager* mgr, u32 host_id);

// Queued into the per-tick NPC edge batch, not sent immediately.
void xrr_alife_send_npc_weapon_change(XrrNetManager* mgr, u32 host_id, pcstr section, u8 slot);

// Re-sends the join's artifact-path table after a mid-session anomaly reshuffle.
void xrr_alife_send_artifact_paths(XrrNetManager* mgr);

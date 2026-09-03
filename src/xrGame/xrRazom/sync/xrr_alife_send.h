#pragma once

class XrrNetManager;

// A-Life entity mirroring, host → peer. Most of this module's writers are
// file-static beside their readers in xrr_alife_send.cpp; these two are here
// because they are called from other TUs.
//
// The module's join-bulk and STATIC_RELEASED / STATIC_LIVE_SET declarations
// still live in xrr_destroyable_sync.h, where they were originally filed.

// Host → all peers: an a-life entity was RELEASED. The peer despawns its
// mirror silently (no death animation — that is NPC_DIED) and the host does
// not keep the entity, so NPC flags are forgotten with it.
void xrr_alife_send_entity_released(XrrNetManager* mgr, u32 host_id);

// Host → all peers: an online NPC switched weapon. Coalesced into the
// per-tick NPC_EDGE_BATCH rather than sent as its own reliable message.
void xrr_alife_send_npc_weapon_change(XrrNetManager* mgr, u32 host_id, pcstr section, u8 slot);

// Host → all peers: the artifact spawn-path table, rebuilt from the Lua
// collector. Same JOIN_ARTIFACT_PATHS payload the join bulk sends, so a
// mid-session anomaly reshuffle reaches peers already in the world.
void xrr_alife_send_artifact_paths(XrrNetManager* mgr);

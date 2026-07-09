#pragma once

// Shared helper functions for mirror NPC and player dummy state application.
// Extracted from xrr_mirror_apply.cpp for reuse by xrr_player_sync.cpp.

class XrrNetManager;
class CCustomMonster;
class CAI_Stalker;
class CInventoryOwner;
class CObject;

#include "../net/xrr_net_rpc.h"  // for AiStateMask
#include "xrCore/_vector3d.h"    // for Fvector

// Apply NET deque update for interpolation. timestamp_ms is the wall-clock
// instant the snapshot represents in the receiver's clock space (already
// translated from the sender's clock by the caller). Used as
// CCustomMonster::net_update::dwTimeStamp; regular spacing here is what lets
// the engine's interpolator render smoothly.
// Called from both NPC mirror sync and player dummy sync.
void apply_net_update(CCustomMonster* mon, u16 mask,
    const Fvector& pos, float body_yaw, float torso_yaw, float torso_pitch, float torso_roll, float health,
    u32 timestamp_ms);

// Apply strapped mode to weapon.
void apply_strapped_mode(CAI_Stalker* st, u8 flags, u8 slot, u16 client_id);

// Apply firing-edge state for NPC mirrors: knife stabs (FLAG_FIRING edge) and
// reload puppeting (FLAG_RELOAD edge). Bullet fire is driven separately by the
// reliable NPC_SHOTS channel (xrr_apply_npc_shots), not from here.
// Player proxies use CProxyStalker::apply_fire() instead.
void apply_firing_state(XrrNetManager* mgr, CAI_Stalker* st, u8 flags, u16 client_id);

// Replay exactly `shells` bullet shots on the owner's active weapon by
// extending the in-flight fire queue (never restarting — that would drop queued
// shells under bunched arrivals). Shared replay for mirror NPCs (NPC_SHOTS),
// player proxies AND actor-class peer avatars (ACTOR_SHOTS) — everything used
// lives on CInventoryOwner. Purely visual: mirror bullets deal no damage
// (SendHitAllowed: mirror-NPC gate + the vanilla non-control-actor gate).
// Defined in xrr_mirror_apply.cpp.
void fire_mirror_shells(XrrNetManager* mgr, CInventoryOwner* st, u8 shells);

// True when the resolved dummy (player proxy OR actor-class peer avatar) is
// scoped / ADS / glassing — reads the active item's IsZoomed(), which both
// CProxyStalker (CAI_Stalker) and CXrrPeerAvatar (CActor) expose identically
// via CInventoryOwner (binoculars included, same zoom-flag mechanism). Grants
// the AI-broadcast / crow "scope tier". Defined in xrr_mirror_apply.cpp.
bool xrr_dummy_is_scoped(CObject* dummy);

// Apply stalker flags for NPC mirrors (body/movement/mental state, strap, firing).
// Player proxies use CProxyStalker::apply_flags() instead.
void apply_stalker_flags(XrrNetManager* mgr, CAI_Stalker* st, u8 flags, u8 slot, u8 vtier, u16 client_id);

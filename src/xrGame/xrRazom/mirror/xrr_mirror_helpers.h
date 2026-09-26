#pragma once

// State-application helpers shared by mirror NPCs and player dummies.

class XrrNetManager;
class CCustomMonster;
class CAI_Stalker;
class CInventoryOwner;
class CObject;

#include "../net/xrr_net_rpc.h"
#include "xrCore/_vector3d.h"

// timestamp_ms: the snapshot's instant in the receiver's clock, already translated
// by the caller; regular spacing is what lets the engine interpolator render smoothly.
void apply_net_update(CCustomMonster* mon, u16 mask,
    const Fvector& pos, float body_yaw, float torso_yaw, float torso_pitch, float torso_roll, float health,
    u32 timestamp_ms);

void apply_strapped_mode(CAI_Stalker* st, u8 flags);

// Knife stabs and reload edges only; bullets arrive through the NPC_SHOTS replay.
void apply_firing_state(XrrNetManager* mgr, CAI_Stalker* st, u8 flags, u16 client_id);

// Adds `shells` to any in-flight burst. Visual only: the bullets deal no damage.
void fire_mirror_shells(XrrNetManager* mgr, CInventoryOwner* st, u8 shells);

bool xrr_dummy_is_scoped(CObject* dummy);

void apply_stalker_flags(XrrNetManager* mgr, CAI_Stalker* st, u8 flags, u8 slot, u8 vtier, u16 client_id);

#pragma once
#include "xrCore/_types.h"

// The AI_FLAGS wire byte.
enum AiFlagBit : u8
{
    FLAG_CROUCH    = 0x01,
    FLAG_RUN       = 0x02,  // NPC path only
    FLAG_SPRINT    = 0x04,  // NPC path only
    // The player-proxy path reuses the RUN/SPRINT bits; the two encode paths are exclusive.
    FLAG_AIM       = 0x02,
    FLAG_SAFE      = 0x04,  // weapon lowered
    // mental_state as a 2-bit field: 00 Free, 01 Danger, 10 Panic.
    FLAG_MENTAL_LO = 0x08,
    FLAG_MENTAL_HI = 0x10,
    FLAG_STRAPPED  = 0x20,
    FLAG_FIRING    = 0x40,
    FLAG_RELOAD    = 0x80,
};

static_assert(u8(FLAG_AIM) == u8(FLAG_RUN),     "FLAG_AIM and FLAG_RUN must share the same bit");
static_assert(u8(FLAG_SAFE) == u8(FLAG_SPRINT),  "FLAG_SAFE and FLAG_SPRINT must share the same bit");

// A bit in the player proxy's trailing MovingState() word: EMoveCommand stops at
// 1<<14 and engine consumers test specific mcX bits, so the top half is inert there.
static const u32 XRR_MSTATE_WOUNDED = (1ul << 31);

// Monster flags reuse stalker bits; the encode/decode paths are type-branched.
static const u8 FLAG_MONSTER_MELEE       = 0x01;
// Bloodsucker visibility: neither bit set = fully visible.
static const u8 FLAG_MONSTER_VIS_PARTIAL = 0x08;
static const u8 FLAG_MONSTER_VIS_NONE    = 0x10;
static const u8 FLAG_MONSTER_JUMP        = 0x20;
static const u8 FLAG_MONSTER_JUMP_GROUND = 0x40;  // CControlJump landing phase

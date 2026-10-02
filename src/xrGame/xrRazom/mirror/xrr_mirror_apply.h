#pragma once

// Peer-side application of host NPC state onto mirror NPCs.

struct lua_State;
class XrrReader;
class CAI_Stalker;

void xrr_apply_npc_state_bulk(lua_State* L, XrrReader& rd);

void xrr_apply_npc_script_anim(XrrReader& rd);

// The ALIFE_NPC_SCRIPT_ANIM add, shared with the mirror's spawn-time setup.
void xrr_mirror_add_script_anim(CAI_Stalker* st, const char* anim, bool hand_usage,
                                bool use_movement_ctrl);

void xrr_apply_npc_shots(XrrReader& rd);

// Session boundary: also re-baselines the bulk sender timeline.
void xrr_clear_monster_ability_state();

// Must run on every mirror teardown: a recycled client_id must not inherit a stale ability edge.
void xrr_erase_monster_ability_state(u16 client_id);

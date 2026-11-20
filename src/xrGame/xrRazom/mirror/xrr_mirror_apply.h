#pragma once

// Peer-side application of host NPC state onto mirror NPCs.

struct XrrDown;
class CAI_Stalker;
class CCustomMonster;

void xrr_apply_npc_state_bulk(XrrDown& down);

void xrr_apply_npc_script_anim(XrrDown& down);

// The ALIFE_NPC_SCRIPT_ANIM add, shared with the mirror's spawn-time setup.
void xrr_mirror_add_script_anim(CAI_Stalker* st, const char* anim, bool hand_usage,
                                bool use_movement_ctrl);

void xrr_apply_npc_shots(XrrDown& down);

// Session boundary: also re-baselines the bulk sender timeline.
void xrr_clear_monster_ability_state();

// Must run on every mirror teardown: a recycled id must not inherit a stale ability edge.
void xrr_erase_monster_ability_state(u16 id);

// Host only. `action` is a MonsterControlEdge code; `arg` is 0 unless the edge
// carries jump entry-state / rotation-jump flags.
void xrr_send_monster_control_edge(u16 host_id, u8 action, u8 arg = 0);

// Live mirror, each UpdateCL once XFORM holds the drawn pose. Missiles, props and the
// actor collide with the capsule, which vanilla moves only from the skipped AI path step.
void xrr_mirror_follow_capsule(CCustomMonster* mon);

#pragma once
#include "xrr_net_rpc.h"
#include "xrr_dispatch_ctx.h"

struct lua_State;
struct XrrReader;
struct XrrSectionPlacement;
class  XrrNetManager;

// The PDA domain: the shared task journal, the NPC quest handshake, statistics
// and ranking, the PDA info blob, PDA-revealed stashes and the RF frequency table.

// false = the message is not ours.
bool xrr_dispatch_pda_up  (XrrMsgType type, XrrUp& up);
bool xrr_dispatch_pda_down(XrrMsgType type, XrrDown& down);

// Task journal

// Drops personal tasks itself, covering every caller.
void xrr_pda_send_task_update(XrrHost& host, pcstr task, u32 giver_id, u16 stage,
                              u32 target_id, pcstr title, pcstr descr);

// squad_srv_id resolves to a mirrorable member, like a task target.
void xrr_pda_send_task_enemy_spot(XrrHost& host, pcstr task_id, bool show,
                                  u32 squad_srv_id);

// A task state pushed rather than derived (completed/failed).
void xrr_pda_send_forced_task_state(XrrNetManager* mgr, pcstr task_id, u8 state);

// Pushes the six values in wire order.
void xrr_lua_push_section_placement(lua_State* L, const XrrSectionPlacement& placement);

// NPC quest handshake

void xrr_pda_send_quest_list_request(XrrPeer& peer, u32 npc_host_id);
void xrr_pda_send_quest_list_response(HSteamNetConnection conn,
                                      u32 npc_host_id, const char* blob, size_t blob_len);
// fetch_sec is empty for non-fetch tasks.
void xrr_pda_send_quest_accept(XrrPeer& peer, pcstr task_id, u32 npc_host_id,
                               pcstr fetch_sec, u32 fetch_count);
void xrr_pda_send_quest_skip(XrrPeer& peer, u32 npc_host_id);
// Money and items only; reward goodwill replicates through the engine setter hook.
void xrr_pda_send_quest_reward(XrrHost& host, pcstr task_id, s32 money,
                               pcstr items_blob);

// Statistics, ranking, PDA blobs

// target_netid 0 = everyone.
void xrr_pda_send_stat_increment(XrrHost& host, u64 target_netid, pcstr key,
                                 u8 count, s16 rank_delta, s16 rep_delta);

void xrr_pda_send_ranking_request(XrrPeer& peer, u32 actor_rank);
void xrr_pda_send_ranking_response(HSteamNetConnection conn, const char* blob, size_t blob_len);

// box_id is a static all.spawn invbox: the same id on both machines.
void xrr_pda_send_stash_reveal(XrrPeer& peer, u32 box_id, pcstr hint);

void xrr_pda_send_rf_bind(XrrHost& host, const char* blob, size_t blob_len);

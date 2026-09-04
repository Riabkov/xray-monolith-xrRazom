#pragma once
#include "xrr_net_rpc.h"   // XrrMsgType

struct lua_State;
struct XrrReader;
class  XrrNetManager;

// The PDA domain: the shared task journal, the NPC quest handshake, statistics
// and ranking, the PDA info blob, PDA-revealed stashes and the RF frequency
// table. Readers live in xrr_rpc_pda.cpp.

// Inbound dispatch for this domain's rows; false = the message is not ours.
bool xrr_dispatch_pda_msg(lua_State* L, XrrMsgType type, XrrReader& rd,
                          HSteamNetConnection sender);

// ── Task journal ─────────────────────────────────────────────────────────────

// TASK_UPDATE — a task the local actor acquired or advanced. Drops personal
// tasks itself rather than at the callers, so the give, the check_task
// rebroadcast and the target-drift rebroadcast are all covered at once.
void xrr_pda_send_task_update(XrrNetManager* mgr, pcstr task, u32 giver_id, u16 stage,
                              u32 target_id, pcstr title, pcstr descr);

// TASK_ENEMY_SPOT — assault-task "Unknown enemy" red spot. squad_srv_id is the
// enemy squad's srv id, resolved to a mirrorable member exactly like a task
// target so the peer anchor chain applies.
void xrr_pda_send_task_enemy_spot(XrrNetManager* mgr, pcstr task_id, bool show,
                                  u32 squad_srv_id);

// FORCED_TASK — a task state pushed rather than derived (completed/failed).
void xrr_pda_send_forced_task_state(XrrNetManager* mgr, pcstr task_id, u8 state);

// ── NPC quest handshake ──────────────────────────────────────────────────────

void xrr_pda_send_quest_list_request(XrrNetManager* mgr, u32 npc_host_id);
void xrr_pda_send_quest_list_response(XrrNetManager* mgr, HSteamNetConnection conn,
                                      u32 npc_host_id, const char* blob, size_t blob_len);
// fetch_sec / fetch_count carry the peer's chosen fetch item; empty for
// non-fetch tasks.
void xrr_pda_send_quest_accept(XrrNetManager* mgr, pcstr task_id, u32 npc_host_id,
                               pcstr fetch_sec, u32 fetch_count);
void xrr_pda_send_quest_skip(XrrNetManager* mgr, u32 npc_host_id);
// Host-authoritative: also lands the reward goodwill on the peers' proxies, the
// canonical store, so a later snapshot/restore carries it.
void xrr_pda_send_quest_reward(XrrNetManager* mgr, pcstr task_id, s32 money,
                               pcstr items_blob, pcstr gw_blob);

// ── Statistics, ranking, PDA blobs ───────────────────────────────────────────

// STAT_INCREMENT to one player; target_netid 0 = everyone.
void xrr_pda_send_stat_increment(XrrNetManager* mgr, u64 target_netid, pcstr key,
                                 u8 count, s16 rank_delta, s16 rep_delta);
void xrr_pda_send_stat_increment_all(XrrNetManager* mgr, pcstr key, u8 count,
                                     s16 rank_delta, s16 rep_delta);

void xrr_pda_send_ranking_request(XrrNetManager* mgr, u32 actor_rank);
void xrr_pda_send_ranking_response(XrrNetManager* mgr, HSteamNetConnection conn,
                                   const char* blob, size_t blob_len);

void xrr_pda_send_info(XrrNetManager* mgr, const char* blob, size_t blob_len);

// Peer → host: a looted NPC PDA revealed stash `box_id` (static all.spawn invbox
// — identity id on both machines). Host assigns the authoritative content and
// places its own map spot, which the stash channel then broadcasts to every peer.
void xrr_pda_send_stash_reveal(XrrNetManager* mgr, u32 box_id, pcstr spot_type, pcstr hint);

// Host → all peers: opaque RF-receiver frequency-table blob (see RF_BIND).
void xrr_pda_send_rf_bind(XrrNetManager* mgr, const char* blob, size_t blob_len);

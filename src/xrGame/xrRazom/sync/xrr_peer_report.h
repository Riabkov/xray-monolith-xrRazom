#pragma once
#include <steam/steamnetworkingtypes.h>

struct XrrReader;
struct XrrUp;
struct XrrDown;
class XrrNetManager;
struct lua_State;
struct PeerPlayerData;
struct XrrHost;
struct XrrPeer;

// Peer-authored state the HOST persists: rank/reputation, PDA game_statistics
// counts, survival condition and a key->value var store. The host stores it in
// PeerDb and pushes it back at the next proxy spawn. Each message has one layout
// both ways: a report up (stored), a restore down (applied).

// PEER_PROGRESS: peer-authored rank/rep and money

void xrr_handle_peer_progress(XrrUp& c);
void xrr_handle_peer_progress(XrrDown& c);

void xrr_send_peer_progress_restore(XrrNetManager* mgr, u64 peer_netid, s32 rank, s32 rep,
                                    u32 money);

// ~0.5 s poll.
void xrr_peer_progress_poll(XrrPeer& peer);

void xrr_handle_peer_progress_delta(XrrReader& rd, lua_State* L);

// Host ~500 ms tick: forward each proxy's rank/rep drift since its baseline.
void xrr_peer_progress_delta_tick(XrrHost& host);

// Host-side, on proxy release: fold drift the periodic tick hasn't forwarded
// yet into the persisted totals, so it survives to the peer's rejoin re-seed.
void xrr_absorb_proxy_progress_drift(u16 proxy_id, PeerPlayerData& pd);

// PEER_STATS / PEER_CONDITION: opaque peer-authored blobs

// PDA game_statistics counts. Host persists the opaque blob; peer restore
// applies it with a SET (never increments), so it can't re-award rank/rep.
void xrr_handle_peer_stats(XrrUp& c);
void xrr_handle_peer_stats(XrrDown& c);
void xrr_send_peer_stats_restore(XrrNetManager* mgr, u64 peer_netid, pcstr blob);

// Lua pushes the freshly serialized blob (~1 s, plus a final flush on level
// change); this owns the arming and change gate.
void xrr_peer_stats_set(pcstr blob);

// Survival condition (satiety/thirst/sleep).
void xrr_handle_peer_condition(XrrUp& c);
void xrr_handle_peer_condition(XrrDown& c);
void xrr_send_peer_condition_restore(XrrNetManager* mgr, u64 peer_netid, pcstr blob);

void xrr_peer_condition_set(pcstr blob);

// Session end: the condition and stats windows' last push, from the Lua collectors'
// return values. The caller ensures a live actor.
void xrr_peer_reports_final_flush(lua_State* L);

// Re-arms the three reporters and clears the PEER_VAR local mirror. Session
// boundary only (end_session) — it discards live peer vars.
void xrr_peer_report_session_reset();

// PEER_VAR: peer-authored key->value store

// peer->host set (persist into PeerDb; empty value deletes) or host->peer
// restore push (local mirror, polled via XrrPlayers():GetPeerVar).
constexpr u32 XRR_PEER_VAR_KEY_MAX   = 64;
constexpr u32 XRR_PEER_VAR_VALUE_MAX = 4096;
constexpr u32 XRR_PEER_VAR_COUNT_MAX = 32;
void xrr_handle_peer_var(XrrUp& c);
void xrr_handle_peer_var(XrrDown& c);

void xrr_send_peer_var_set(XrrNetManager* mgr, pcstr key, pcstr value);
void xrr_send_peer_var_push(XrrNetManager* mgr, u64 peer_netid, pcstr key, pcstr value);

// This machine's own vars. On a peer, seeded by the host's restore push and
// updated on every set. Cleared by xrr_peer_report_session_reset().
void  xrr_local_peer_var_store(pcstr key, pcstr value);  // empty value deletes
pcstr xrr_local_peer_var(pcstr key);                     // "" when unset
bool  xrr_local_peer_var_fits(pcstr key);                // the host's count cap admits it

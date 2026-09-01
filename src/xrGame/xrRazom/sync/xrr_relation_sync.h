#pragma once

#include <steam/steamnetworkingtypes.h>

class XrrReader;
class XrrNetManager;
struct lua_State;
struct PeerPlayerData;
class CSE_Abstract;

// Host-side: send the proxy's community goodwill to the owning peer (goodwill is
// host-authoritative — combat cascade + quest rewards land on the proxy).
void xrr_send_relation_sync(u16 proxy_id);

// Coalesced wrapper for the per-hit path (the send is an O(Level().Objects)
// sweep — full-auto fire must not pay it per bullet). Leading edge sends
// immediately; hits inside the 250 ms window collapse into one deferred send
// flushed by xrr_relation_sync_flush_tick (XrrNetManager::update, host side).
void xrr_request_relation_sync(u16 proxy_id);
void xrr_relation_sync_flush_tick();

// Peer-side: apply community goodwill to local actor. No longer carries rank/rep.
void xrr_handle_relation_sync(XrrReader& rd);

// Host-side: push one late-online stalker's effective personal goodwill toward
// every connected peer's proxy (RELATION_SYNC wire, empty community section).
// The proxy-spawn RELATION_SYNC covers only NPCs online at that moment; without
// this edge an NPC coming online later never reaches the peer's crosshair.
void xrr_send_npc_goodwill_on_online(u16 npc_id);

// COMMUNITY_RELATIONS: host → peer c2c-matrix sync (see xrr_net_rpc.h).
// Snapshot is sent per peer at proxy spawn; deltas ride the
// xrr_on_community_relation_set bridge hook on every host-side change.
void xrr_send_community_relations_snapshot(u64 peer_netid);
void xrr_handle_community_relations(XrrReader& rd);

// NPC_COMMUNITY_CHANGE (peer-side): apply a host NPC's mid-session community
// swap onto the local mirror + its CSE (see xrr_net_rpc.h).
void xrr_handle_npc_community_change(XrrReader& rd);

// Host-side: capture a proxy's per-actor community-goodwill overlay + NPCs' personal
// goodwill toward it into PeerPlayerData (on release / save), and re-apply it onto a
// freshly-spawned proxy id (on spawn). Rank/rep are NOT snapshotted here — PEER_PROGRESS
// owns those in PeerDb. Both are host-only relation-registry operations.
void xrr_snapshot_proxy_relations(u16 proxy_id, PeerPlayerData& pd);
void xrr_restore_proxy_relations(u16 new_proxy_id, const PeerPlayerData& pd);

// Host-side, on proxy release: fold the cascade credit the periodic
// PEER_PROGRESS_DELTA tick has not forwarded yet into the persisted totals, so
// the last window's worth of rank/rep survives to the peer's rejoin re-seed.
void xrr_absorb_proxy_progress_drift(u16 proxy_id, PeerPlayerData& pd);

// Apply a quest-reward community-goodwill blob ("comm:delta,comm:delta") onto
// every connected peer's proxy (the canonical goodwill store) and push each down.
void xrr_proxy_apply_quest_goodwill(pcstr gw_blob);

// ── [rel-dbg] host-side relation diagnostics ─────────────────────────────────
// The peer's crosshair colour is computed on the PEER from mirror→actor data,
// while the attack decision is the HOST's npc→proxy attitude — when they
// disagree, this log exposes the host half.

// Log the npc→proxy attitude breakdown (personal / community-goodwill / c2c /
// rank+rep residual) — the exact sum the engine's enemy evaluation uses.
// Throttled per (npc, proxy) pair; called when an NPC hit lands on a proxy —
// a permanent canary: NPCs shooting a proxy the sum says they shouldn't is
// exactly the bug class this subsystem keeps growing.
void xrr_debug_log_npc_attitude(u16 npc_id, u16 proxy_id);

// PEER_PROGRESS: peer-authored rank/rep. peer→host report (persist into PeerDb +
// mirror onto proxy) or host→peer restore (seed the recreated actor on spawn).
void xrr_handle_peer_progress(XrrReader& rd, HSteamNetConnection sender, lua_State* L);

// PEER_PROGRESS_DELTA (peer-side): apply host-forwarded cascade rank/rep earned
// by this peer's proxy (kills, per-hit attack rep, fight help) via vanilla
// game_statistics.increment_rank/reputation (Lua OnProgressDelta).
void xrr_handle_peer_progress_delta(XrrReader& rd, lua_State* L);

// Host ~500 ms tick: forward each proxy's rank/rep drift since its baseline to
// the owning peer (see PEER_PROGRESS_DELTA in xrr_net_rpc.h). No-op off host.
void xrr_peer_progress_delta_tick();

// PEER_STATS: peer-authored PDA game_statistics counts. peer→host report (persist the
// opaque blob into PeerDb) or host→peer restore (apply onto game_statistics on spawn —
// the Lua applier SETs counts, so it can't re-award rank/rep).
void xrr_handle_peer_stats(XrrReader& rd, HSteamNetConnection sender, lua_State* L);

// PEER_CONDITION: peer-authored survival condition (satiety/thirst/sleep). peer→host
// report (persist the opaque blob into PeerDb) or host→peer restore (apply onto the
// recreated actor on spawn — faithful: SET the levels, checkpoints re-baseline).
void xrr_handle_peer_condition(XrrReader& rd, HSteamNetConnection sender, lua_State* L);

// ── Peer-report senders: the outbound half of the three domains above ────────
// All three share one discipline. The peer's actor is recreated on every level
// transition, QuickLoad and rejoin at its fresh-default rank/rep/statistics/
// condition, and that happens BEFORE the host's RESTORE lands. So each reporter
// disarms when it sees a new CActor and stays disarmed until the matching
// seed_*_baseline re-arms it — otherwise the poll in that window ships defaults
// and clobbers the persisted PeerDb value. The seeds record the restored actor
// pointer too, so poll-first and restore-first both converge.

// Peer-side ~0.5 s poll: report rank/reputation to the host when it changes.
// Driven from XrrNetManager::update. No-op on the host.
void xrr_poll_peer_progress(XrrNetManager* mgr);

// Peer-side: Lua pushes the freshly serialized game_statistics blob (~1 s, plus
// a final flush on level change); this owns the arming and change gate.
void xrr_set_local_stats_blob(XrrNetManager* mgr, pcstr blob);

// Peer-side: same for survival condition (satiety/thirst/sleep).
void xrr_set_local_condition_blob(XrrNetManager* mgr, pcstr blob);

// Re-arm the three reporters above and clear the PEER_VAR local mirror for the
// next session. Called from end_session, and from nowhere else — it discards
// live peer vars, so it is a session boundary, not a re-arm point.
void xrr_peer_report_session_reset();

// PEER_VAR: peer-authored key→value store. peer→host set (persist into PeerDb,
// sidecar v11; empty value deletes) or host→peer restore push (local mirror,
// polled from Lua via XrrPlayers():GetPeerVar). Caps shared with the Lua
// bindings (own-var set + the host-side Of() seam).
constexpr u32 XRR_PEER_VAR_KEY_MAX   = 64;
constexpr u32 XRR_PEER_VAR_VALUE_MAX = 4096;
constexpr u32 XRR_PEER_VAR_COUNT_MAX = 32;
void xrr_handle_peer_var(XrrReader& rd, HSteamNetConnection sender);

// This machine's own vars. On a peer, seeded by the host's restore push at
// proxy spawn and updated on every set; the host may use it as session-scoped
// scratch (its own state rides the actor pstor in the savegame instead).
// Cleared by xrr_peer_report_session_reset().
void  xrr_local_peer_var_store(pcstr key, pcstr value);  // empty value deletes
pcstr xrr_local_peer_var(pcstr key);                     // "" when unset

// Peer-side: mirror the local actor's rank/rep onto its alife server entity, which
// the PDA ranking leaderboard reads (the peer never saves, so it'd stay stale).
void xrr_sync_actor_se_progress(s32 rank, s32 rep);

// PEER_DISGUISE (host-side): a peer reported a disguise community change. Re-apply
// the reported community onto that peer's proxy so host-run NPCs treat it correctly,
// and record it as a RUNTIME-ONLY PeerPlayerData::disguise_faction (never persisted).
void xrr_handle_peer_disguise(XrrReader& rd, HSteamNetConnection sender);

// Apply a bare disguise community (e.g. "dolg") onto an ONLINE proxy/dummy object,
// the C++ equivalent of CScriptGameObject::SetCharacterCommunity("actor_<comm>").
// Mid-session changes only (PEER_DISGUISE / faction change / expose) — no-op if the
// object isn't online; for a freshly-spawned proxy use xrr_seed_cse_community below.
void xrr_apply_disguise_community(u16 obj_id, pcstr bare_community);

// Spawn-time counterpart for a proxy CSE that is NOT online yet: seed the community
// (m_community_index + matching s_team) on the server entity before switch_online so
// CharacterInfo().Init applies it natively during net_Spawn. A live-entity apply from
// the spawn call stack always misses — the client CObject is created asynchronously.
void xrr_seed_cse_community(CSE_Abstract* se, pcstr bare_community);

// PEER_FACTION_CHANGE (host-side): a peer reported a permanent TRUE-faction change
// (vanilla set_actor_true_community). Writes the PERSISTED PeerPlayerData::faction and,
// when the peer isn't currently disguised, applies it onto the live proxy and mirrors it
// to the other peers' local copies. Unlike the disguise field, this DOES persist.
void xrr_handle_peer_faction_change(XrrReader& rd, HSteamNetConnection sender);

// HOST_FACTION_SET (peer-side): the host commanded this peer to change its TRUE
// faction (DRX cf-task redirect). Hands the bare community to Lua (OnHostFactionSet),
// which applies it via vanilla gameplay_disguise.update_default; the peer's poll then
// reports it back so the host persists + applies the proxy + mirrors to other peers.
void xrr_handle_host_faction_set(XrrReader& rd, lua_State* L);

// ── Disguise v2 (host-authoritative suspicion / exposure) ────────────────────

// PEER_DISGUISE_INPUT (host-side): store a peer's reported actor-owned suspicion
// inputs (item_factor + spike) into its PeerPlayerData for the host evaluator.
void xrr_handle_peer_disguise_input(XrrReader& rd, HSteamNetConnection sender);

// DISGUISE_EXPOSE (peer-side): the host saw through this peer's disguise. Hands the
// payload to the Lua peer (OnDisguiseExpose) to run the local half of expose_actor.
void xrr_handle_disguise_expose(XrrReader& rd, lua_State* L);

// DISGUISE_RESTORE (peer-side): seed/arm the local disguise state at (re)spawn.
// Hands the bare community ("" = not disguised) to Lua (OnDisguiseRestore), which
// re-applies a non-empty one via vanilla set_comm and arms the disguise reporter.
void xrr_handle_disguise_restore(XrrReader& rd, lua_State* L);

// Host-side accessors for the Lua suspicion evaluator (xrr_patch_disguise host
// branch). All resolve PeerPlayerData from a proxy's host-side object id.
//   *_faction      — bare community ("" if not disguised / unknown)
//   *_item_factor  — last reported 100−weighted-avg equipment factor (default 100)
//   *_spike        — last reported sudden-action spike (default 0)
const char* xrr_proxy_disguise_faction(u32 proxy_id);
const char* xrr_proxy_true_faction(u32 proxy_id);
u8          xrr_proxy_disguise_item_factor(u32 proxy_id);
u8          xrr_proxy_disguise_spike(u32 proxy_id);

// Host-side exposure: revert the proxy to its true community (clears the runtime
// disguise) and notify the owning peer (DISGUISE_EXPOSE) so it runs the local half
// of vanilla expose_actor. The faction-matrix relation/goodwill hits + per-proxy
// memory×10 stay in the Lua evaluator (they reuse game_relations / its own state).
void xrr_expose_proxy(u16 proxy_id, u8 is_enem, s32 rep_hit, const char* npc_community);

// DISGUISE_SUSPICION (peer-side): cache the host-computed suspicion meter (0..100) for
// this peer's proxy; the peer's vanilla disguise-bar override reads it via the getter.
void xrr_handle_disguise_suspicion(XrrReader& rd);
u8   xrr_peer_disguise_suspicion();

// Host-side: push a proxy's current suspicion meter to its owning peer (the Lua
// evaluator sends on change). No-op off host / for an unmapped proxy.
void xrr_send_disguise_suspicion(u16 proxy_id, u8 suspicion);

// DISGUISE_MIRROR (peer-side): apply player <netid>'s disguise community onto this
// client's local copy of that player (cosmetic — faction colour / nameplate / crosshair).
void xrr_handle_disguise_mirror(XrrReader& rd);

// ── Disguise v2 host suspicion evaluator (promoted from xrr_patch_disguise) ───
// Config setters, pushed from Lua refresh_host_config — the values live in MCM
// (ui_options) and plugins\disguise.ltx, both Lua-read; C++ only stores them.
// set_cfg marks the config loaded; the tick no-ops until it arrives.
void xrr_disguise_set_cfg(float break_point, float usual_memory_limit,
                          float enemy_memory_limit, float memory_multi);
void xrr_disguise_set_factors(bool distance_en, float distance_factor,
                              bool stay_time_en, float stay_time_factor,
                              bool speed_en, float speed_factor);
void xrr_disguise_set_awareness(float a0, float a1, float a2,
                                float a3, float a4, float a5);

// Host per-tick evaluator (self-throttled to ~4 Hz), called from
// XrrNetManager::update. For every disguised proxy it runs vanilla's
// calculate_npc_suspicion against each online stalker that sees it, keeps the
// per-proxy per-NPC suspicion memory, pins ally goodwill (host actor +
// companions see through a teammate's disguise), and on break_point calls the
// Lua penalty half (XrrDisguiseExposePenalty — faction-matrix hits are
// game_relations Lua) before xrr_expose_proxy. No-op off host, without peers,
// or before the config push.
void xrr_disguise_host_tick();

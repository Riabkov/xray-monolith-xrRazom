#pragma once
#include <steam/steamnetworkingtypes.h>

class XrrReader;
class XrrNetManager;
struct lua_State;
struct PeerPlayerData;

// Peer-authored state the HOST persists: rank/reputation, PDA game_statistics
// counts, survival condition and a small key→value var store. The peer owns the
// value; the host stores it in PeerDb and pushes it back at the next proxy spawn.

// The three polled domains disarm on seeing a new CActor and stay disarmed until
// seed_*_baseline re-arms them: the peer's actor is recreated at fresh defaults
// before the host's RESTORE lands, and an unarmed poll would ship those defaults
// over PeerDb. PEER_VAR has no poll and needs no arming.

// Peer-side: mirror the local actor's rank/rep onto its alife server entity, which
// the PDA ranking leaderboard reads (the peer never saves, so it'd stay stale).
void xrr_sync_actor_se_progress(s32 rank, s32 rep);

// ── PEER_PROGRESS: peer-authored rank/rep ────────────────────────────────────

// peer→host report (persist into PeerDb + mirror onto proxy) or host→peer
// restore (seed the recreated actor on spawn).
void xrr_handle_peer_progress(XrrReader& rd, HSteamNetConnection sender, lua_State* L);

// Host → one peer: the restore half. The peer→host report half is a static
// beside xrr_peer_progress_poll, its only caller. Same for stats and condition.
void xrr_send_peer_progress_restore(XrrNetManager* mgr, u64 peer_netid, s32 rank, s32 rep);

// Peer-side ~0.5 s poll: report rank/reputation to the host when it changes.
// Driven from XrrNetManager::update. No-op on the host.
void xrr_peer_progress_poll(XrrNetManager* mgr);

// PEER_PROGRESS_DELTA (peer-side): apply host-forwarded cascade rank/rep earned
// by this peer's proxy (kills, per-hit attack rep, fight help) via vanilla
// game_statistics.increment_rank/reputation (Lua OnProgressDelta).
void xrr_handle_peer_progress_delta(XrrReader& rd, lua_State* L);

// Host ~500 ms tick: forward each proxy's rank/rep drift since its baseline to
// the owning peer (see PEER_PROGRESS_DELTA in xrr_net_rpc.h). No-op off host.
void xrr_peer_progress_delta_tick();

// Host-side, on proxy release: fold the cascade credit the periodic
// PEER_PROGRESS_DELTA tick has not forwarded yet into the persisted totals, so
// the last window's worth of rank/rep survives to the peer's rejoin re-seed.
void xrr_absorb_proxy_progress_drift(u16 proxy_id, PeerPlayerData& pd);

// ── PEER_STATS / PEER_CONDITION: opaque peer-authored blobs ──────────────────

// PEER_STATS: PDA game_statistics counts. peer→host report (persist the opaque
// blob into PeerDb) or host→peer restore (apply onto game_statistics — the Lua
// applier SETs counts, so it can't re-award rank/rep).
void xrr_handle_peer_stats(XrrReader& rd, HSteamNetConnection sender, lua_State* L);
void xrr_send_peer_stats_restore(XrrNetManager* mgr, u64 peer_netid, pcstr blob);

// Peer-side: Lua pushes the freshly serialized game_statistics blob (~1 s, plus
// a final flush on level change); this owns the arming and change gate.
void xrr_peer_stats_set(XrrNetManager* mgr, pcstr blob);

// PEER_CONDITION: survival condition (satiety/thirst/sleep), same shape —
// host-side persist, peer-side restore (faithful: SET the levels, checkpoints
// re-baseline).
void xrr_handle_peer_condition(XrrReader& rd, HSteamNetConnection sender, lua_State* L);
void xrr_send_peer_condition_restore(XrrNetManager* mgr, u64 peer_netid, pcstr blob);

// Peer-side: same for survival condition.
void xrr_peer_condition_set(XrrNetManager* mgr, pcstr blob);

// Re-arm the three reporters above and clear the PEER_VAR local mirror for the
// next session. Called from end_session, and from nowhere else — it discards
// live peer vars, so it is a session boundary, not a re-arm point.
void xrr_peer_report_session_reset();

// ── PEER_VAR: peer-authored key→value store ──────────────────────────────────

// peer→host set (persist into PeerDb, sidecar v11; empty value deletes) or
// host→peer restore push (local mirror, polled from Lua via
// XrrPlayers():GetPeerVar). Caps shared with the Lua bindings (own-var set + the
// host-side Of() seam).
constexpr u32 XRR_PEER_VAR_KEY_MAX   = 64;
constexpr u32 XRR_PEER_VAR_VALUE_MAX = 4096;
constexpr u32 XRR_PEER_VAR_COUNT_MAX = 32;
void xrr_handle_peer_var(XrrReader& rd, HSteamNetConnection sender);

// Same wire shape both ways: peer→host set, host→one-peer restore push.
void xrr_send_peer_var_set(XrrNetManager* mgr, pcstr key, pcstr value);
void xrr_send_peer_var_push(XrrNetManager* mgr, u64 peer_netid, pcstr key, pcstr value);

// This machine's own vars. On a peer, seeded by the host's restore push at
// proxy spawn and updated on every set; the host may use it as session-scoped
// scratch (its own state rides the actor pstor in the savegame instead).
// Cleared by xrr_peer_report_session_reset().
void  xrr_local_peer_var_store(pcstr key, pcstr value);  // empty value deletes
pcstr xrr_local_peer_var(pcstr key);                     // "" when unset

#pragma once

#include <steam/steamnetworkingtypes.h>

class XrrReader;
class XrrNetManager;
struct lua_State;
class CSE_Abstract;

// Disguise and true-faction identity for a peer's proxy. v1 mirrors the peer's
// own community swap onto its proxy, so host-run NPCs evaluate it, and onto every
// other client's copy for the faction colour. v2 makes the host authoritative:
// it scores suspicion against seeing stalkers and exposes the proxy at the break point.

// PEER_FACTION_CHANGE / HOST_FACTION_SET live here because they write the same
// community field — the persisted one rather than the runtime overlay.

// PEER_DISGUISE (host-side): a peer reported a disguise community change. Re-apply
// the reported community onto that peer's proxy so host-run NPCs treat it correctly,
// and record it as a RUNTIME-ONLY PeerPlayerData::disguise_faction (never persisted).
void xrr_handle_peer_disguise(XrrReader& rd, HSteamNetConnection sender);

// The peer→host half. Self-gating: no-op on the host (whose own disguise affects
// its real NPCs natively) and off a session.
void xrr_send_peer_disguise_report(XrrNetManager* mgr, pcstr community, bool is_disguised);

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

// The peer→host half. Reliable — a faction change must not be lost. Self-gating.
void xrr_send_peer_faction_change(XrrNetManager* mgr, pcstr community);

// HOST_FACTION_SET (peer-side): the host commanded this peer to change its TRUE
// faction (DRX cf-task redirect). Hands the bare community to Lua (OnHostFactionSet),
// which applies it via vanilla gameplay_disguise.update_default; the peer's poll then
// reports it back so the host persists + applies the proxy + mirrors to other peers.
void xrr_handle_host_faction_set(XrrReader& rd, lua_State* L);

// The host→one-peer half, addressed by connection (the DRX cf-task redirect
// answers the peer whose request it is handling). Host-only.
void xrr_send_host_faction_set(XrrNetManager* mgr, HSteamNetConnection conn, pcstr community);

// ── Disguise v2 (host-authoritative suspicion / exposure) ────────────────────

// PEER_DISGUISE_INPUT (host-side): store a peer's reported actor-owned suspicion
// inputs (item_factor + spike) into its PeerPlayerData for the host evaluator.
void xrr_handle_peer_disguise_input(XrrReader& rd, HSteamNetConnection sender);

// The peer→host half, ~2 Hz. Unreliable: dropping one sample only delays
// suspicion a tick. Self-gating.
void xrr_send_peer_disguise_input(XrrNetManager* mgr, u8 item_factor, u8 spike);

// DISGUISE_EXPOSE (peer-side): the host saw through this peer's disguise. Hands the
// payload to the Lua peer (OnDisguiseExpose) to run the local half of expose_actor.
void xrr_handle_disguise_expose(XrrReader& rd, lua_State* L);

// DISGUISE_RESTORE (peer-side): seed/arm the local disguise state at (re)spawn.
// Hands the bare community ("" = not disguised) to Lua (OnDisguiseRestore), which
// re-applies a non-empty one via vanilla set_comm and arms the disguise reporter.
void xrr_handle_disguise_restore(XrrReader& rd, lua_State* L);

// The host→one-peer half. ALWAYS sent at (re)spawn, empty community included: it
// ARMS the peer's PEER_DISGUISE reporter, so its first report can't race ahead
// with stale state and wipe a restored disguise off the proxy. Host-only.
void xrr_send_disguise_restore(XrrNetManager* mgr, u64 peer_netid, pcstr community);

// Host-side accessors for the Lua suspicion evaluator (xrr_patch_disguise host branch);
// all resolve PeerPlayerData from a proxy's host-side object id. *_faction = bare
// community ("" if undisguised); *_item_factor = last reported 100-weighted-avg equip
// factor (default 100); *_spike = last reported sudden-action spike (default 0).
const char* xrr_proxy_disguise_faction(u32 proxy_id);
const char* xrr_proxy_true_faction(u32 proxy_id);
u8          xrr_proxy_disguise_item_factor(u32 proxy_id);
u8          xrr_proxy_disguise_spike(u32 proxy_id);

// Host-side exposure: revert the proxy to its true community (clears the runtime
// disguise) and notify the owning peer (DISGUISE_EXPOSE) so it runs the local
// half of vanilla expose_actor. Only the faction-matrix relation/goodwill hits
// stay in Lua (XrrDisguiseExposePenalty); the memory growth is applied here.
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

// Host → every peer EXCEPT player_netid (a client never mirrors its own disguise —
// vanilla swaps its actor community locally). A hand-rolled peers() loop, not
// send_rpc_all: the exclusion is per-message and joining peers are included.
void xrr_send_disguise_mirror(XrrNetManager* mgr, u64 player_netid, pcstr community);

// Targeted variant — one peer, same wire shape. Join-time seed: the broadcast above
// only fires on change, so without this a joiner never learns the current community
// of the players already in the session.
void xrr_send_disguise_mirror_to(XrrNetManager* mgr, u64 to_netid, u64 player_netid,
                                 pcstr community);

// The host's OWN disguise, mirrored to all peers (player_netid = host snetid).
void xrr_send_my_disguise(XrrNetManager* mgr, pcstr community);

// ── Disguise v2 host suspicion evaluator ─────────────────────────────────────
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

// Host per-tick evaluator (self-throttled ~4 Hz), called from XrrNetManager::update.
// Per disguised proxy runs vanilla calculate_npc_suspicion against each seeing stalker,
// keeps per-proxy per-NPC memory, pins ally goodwill, and on break_point calls the Lua
// penalty half (XrrDisguiseExposePenalty) before xrr_expose_proxy. No-op off host/no peers/pre-config.
void xrr_disguise_host_tick();
